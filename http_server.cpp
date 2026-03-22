#include <iostream>
#include <string>
#include <cstring>
#include <cstdlib>
#include <csignal>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <vector>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <algorithm>
#include <cctype>

namespace fs = std::filesystem;

// -------------------------
// Thread-pool globals
// -------------------------
std::queue<int> task_queue;
std::mutex queue_mutex;
std::condition_variable cv;
bool stop_pool = false;
const int NUM_THREADS = 10;
int server_fd = -1;

// -------------------------
// Signal handler
// -------------------------
void handle_sigint(int) {
    std::cout << "\nSIGINT received. Shutting down HTTP server..." << std::endl;

    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        stop_pool = true;
    }

    cv.notify_all();

    if (server_fd != -1) {
        close(server_fd);
        server_fd = -1;
    }
}

// -------------------------
// URL decode helper
// Example: %2e%2e -> ..
// -------------------------
std::string url_decode(const std::string& input) {
    std::string output;

    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size() &&
            std::isxdigit(static_cast<unsigned char>(input[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(input[i + 2]))) {

            std::string hex = input.substr(i + 1, 2);
            char decoded_char = static_cast<char>(std::strtol(hex.c_str(), nullptr, 16));
            output += decoded_char;
            i += 2;
        } else if (input[i] == '+') {
            output += ' ';
        } else {
            output += input[i];
        }
    }

    return output;
}

// -------------------------
// Content-Type helper
// -------------------------
std::string get_content_type(const std::string& path) {
    if (path.size() >= 5 && path.substr(path.size() - 5) == ".html") return "text/html";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".htm")  return "text/html";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".css")  return "text/css";
    if (path.size() >= 3 && path.substr(path.size() - 3) == ".js")   return "application/javascript";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".png")  return "image/png";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".jpg")  return "image/jpeg";
    if (path.size() >= 5 && path.substr(path.size() - 5) == ".jpeg") return "image/jpeg";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".gif")  return "image/gif";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".txt")  return "text/plain";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".ico")  return "image/x-icon";
    return "application/octet-stream";
}

// -------------------------
// Parse HTTP request
// Only supports GET for now
// Also strips query params
// -------------------------
std::string parse_request(int client_fd, std::string& full_request) {
    char buffer[4096];
    ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer) - 1);

    if (bytes_read <= 0) {
        return "";
    }

    buffer[bytes_read] = '\0';
    full_request.assign(buffer, bytes_read);

    std::cout << "\n----- Full HTTP Request -----\n"
              << full_request
              << "\n-----------------------------\n";

    size_t line_end = full_request.find("\r\n");
    if (line_end == std::string::npos) {
        line_end = full_request.find('\n');
    }
    if (line_end == std::string::npos) {
        return "400 Bad Request";
    }

    std::string first_line = full_request.substr(0, line_end);

    std::istringstream iss(first_line);
    std::string method, path, version;
    iss >> method >> path >> version;

    if (method != "GET" || path.empty()) {
        return "400 Bad Request";
    }

    // Remove query string, e.g. /index.html?x=1 -> /index.html
    size_t qpos = path.find('?');
    if (qpos != std::string::npos) {
        path = path.substr(0, qpos);
    }

    if (path == "/") {
        path = "/index.html";
    }

    return path;
}

// -------------------------
// Secure file loading
// Cybersecurity Challenge fix:
// 1. decode URL
// 2. normalize path
// 3. ensure final path stays inside ./www
// -------------------------
std::string get_file_content(const std::string& raw_path, fs::path& resolved_path) {
    try {
        // Resolve the web root directory
        fs::path base = fs::weakly_canonical("./www");

        // Decode encoded traversal attempts like %2e%2e
        std::string decoded_path = url_decode(raw_path);

        // Must begin with /
        if (decoded_path.empty() || decoded_path[0] != '/') {
            return "";
        }

        // Remove leading slash so it becomes relative to ./www
        fs::path relative_path = decoded_path.substr(1);

        // Combine and normalize
        fs::path candidate = fs::weakly_canonical(base / relative_path);

        // Security check:
        // candidate must still be inside base
        std::string base_str = base.string();
        std::string candidate_str = candidate.string();

        if (candidate_str.rfind(base_str, 0) != 0) {
            std::cout << "Blocked path traversal attempt: " << raw_path
                      << " -> " << candidate_str << std::endl;
            return "";
        }

        if (!fs::exists(candidate) || !fs::is_regular_file(candidate)) {
            return "";
        }

        resolved_path = candidate;

        std::ifstream file(candidate, std::ios::binary);
        if (!file.is_open()) {
            return "";
        }

        std::ostringstream buffer;
        buffer << file.rdbuf();
        return buffer.str();
    } catch (const std::exception& e) {
        std::cerr << "File resolution error: " << e.what() << std::endl;
        return "";
    }
}

// -------------------------
// Send HTTP response
// -------------------------
void send_response(int client_fd,
                   const std::string& content,
                   const std::string& content_type = "text/html",
                   const std::string& status = "") {
    std::string final_status = status.empty()
        ? (content.empty() ? "404 Not Found" : "200 OK")
        : status;

    std::string response = "HTTP/1.1 " + final_status + "\r\n";
    response += "Content-Type: " + content_type + "\r\n";
    response += "Content-Length: " + std::to_string(content.size()) + "\r\n";
    response += "Connection: close\r\n\r\n";

    write(client_fd, response.c_str(), response.size());

    if (!content.empty()) {
        write(client_fd, content.data(), content.size());
    }
}

// -------------------------
// Worker thread
// -------------------------
void worker_thread(int id) {
    while (true) {
        int client_fd;

        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            cv.wait(lock, [] { return !task_queue.empty() || stop_pool; });

            if (stop_pool && task_queue.empty()) {
                std::cout << "Worker " << id << " exiting." << std::endl;
                return;
            }

            client_fd = task_queue.front();
            task_queue.pop();

            std::cout << "Worker " << id
                      << " picked up a client. Queue size now: "
                      << task_queue.size() << std::endl;
        }

        std::string full_request;
        std::string path = parse_request(client_fd, full_request);

        if (path.empty()) {
            close(client_fd);
            continue;
        }

        if (path == "400 Bad Request") {
            send_response(
                client_fd,
                "<h1>400 Bad Request</h1><p>Only valid GET requests are supported.</p>",
                "text/html",
                "400 Bad Request"
            );
            close(client_fd);
            continue;
        }

        fs::path resolved_path;
        std::string content = get_file_content(path, resolved_path);

        if (content.empty()) {
            send_response(
                client_fd,
                "<h1>404 Not Found</h1><p>Requested file not found or blocked.</p>",
                "text/html",
                "404 Not Found"
            );
        } else {
            std::string content_type = get_content_type(resolved_path.string());
            send_response(client_fd, content, content_type, "200 OK");
        }

        close(client_fd);
    }
}

// -------------------------
// Main
// -------------------------
int main(int argc, char* argv[]) {
    int port = 8080;
    if (argc > 1) {
        port = std::stoi(argv[1]);
    }

    signal(SIGINT, handle_sigint);

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt");
        close(server_fd);
        return 1;
    }

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(server_fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, 20) < 0) {
        perror("listen");
        close(server_fd);
        return 1;
    }

    std::vector<std::thread> workers;
    for (int i = 0; i < NUM_THREADS; ++i) {
        workers.emplace_back(worker_thread, i + 1);
    }

    std::cout << "HTTP server listening on port " << port
              << " with thread pool of " << NUM_THREADS << std::endl;

    while (!stop_pool) {
        sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = accept(server_fd, (sockaddr*)&client_addr, &client_len);

        if (client_fd < 0) {
            if (stop_pool) {
                break;
            }
            perror("accept");
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            task_queue.push(client_fd);

            std::cout << "Client queued from "
                      << inet_ntoa(client_addr.sin_addr)
                      << ". Queue size now: "
                      << task_queue.size() << std::endl;
        }

        cv.notify_one();
    }

    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        stop_pool = true;
    }

    cv.notify_all();

    for (auto& worker : workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }

    while (!task_queue.empty()) {
        close(task_queue.front());
        task_queue.pop();
    }

    if (server_fd != -1) {
        close(server_fd);
        server_fd = -1;
    }

    std::cout << "HTTP server shutdown complete." << std::endl;
    return 0;
}