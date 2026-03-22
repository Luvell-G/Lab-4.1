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

std::queue<int> task_queue;
std::mutex queue_mutex;
std::condition_variable cv;
bool stop_pool = false;
const int NUM_THREADS = 10;
int server_fd = -1;

void handle_sigint(int) {
    std::cout << "\nSIGINT received, shutting down server..." << std::endl;

    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        stop_pool = true;
    }

    cv.notify_all();

    if (server_fd != -1) {
        close(server_fd);
    }
}

void worker_thread(int worker_id) {
    while (true) {
        int client_fd;

        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            cv.wait(lock, [] { return !task_queue.empty() || stop_pool; });

            if (stop_pool && task_queue.empty()) {
                return;
            }

            client_fd = task_queue.front();
            task_queue.pop();

            std::cout << "[Worker " << worker_id << "] dequeued client. Queue size: "
                      << task_queue.size() << std::endl;
        }

        char buffer[1024];
        ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer) - 1);

        if (bytes_read > 0) {
            buffer[bytes_read] = '\0';
            std::cout << "[Worker " << worker_id << "] Received: " << buffer << std::endl;

            sleep(3);  // Makes queuing easier to observe

            write(client_fd, buffer, bytes_read);
        }

        close(client_fd);
    }
}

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
        return 1;
    }

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(server_fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }

    if (listen(server_fd, 20) < 0) {
        perror("listen");
        return 1;
    }

    std::vector<std::thread> workers;
    for (int i = 0; i < NUM_THREADS; ++i) {
        workers.emplace_back(worker_thread, i + 1);
    }

    std::cout << "Thread-pool echo server listening on port " << port
              << " with " << NUM_THREADS << " worker threads" << std::endl;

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
            std::cout << "Client queued from " << inet_ntoa(client_addr.sin_addr)
                      << " | Queue size: " << task_queue.size() << std::endl;
        }

        cv.notify_one();
    }

    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        stop_pool = true;
    }

    cv.notify_all();

    for (auto& w : workers) {
        if (w.joinable()) {
            w.join();
        }
    }

    if (server_fd != -1) {
        close(server_fd);
    }

    std::cout << "Server shutdown complete." << std::endl;
    return 0;
}