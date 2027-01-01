class ThreadPool {
public:
    explicit ThreadPool(size_t n) { start(n); }
    ~ThreadPool() { stop(); }
private:
    std::vector<std::thread> workers_;
    std::mutex mtx_;
};