// diag.cpp — see diag.hpp.
#include "diag.hpp"
#include "net.hpp"
#include <android/log.h>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

namespace iosmaps::core::diag {
namespace {
constexpr std::size_t MAX_LINES = 3000, MAX_LINE = 600, MAX_POST = 100 * 1024;
std::mutex mutex;
std::condition_variable wake;
std::deque<std::string> queue;
std::string url, device, build;
bool started = false;
unsigned long long droppedLines = 0, failedPostCount = 0;   // guarded by mutex

void uploader() {
    for (;;) {
        std::string body;
        {
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, std::chrono::seconds(2), [] { return queue.size() > 500; });
            while (!queue.empty() && body.size() + queue.front().size() + 1 < MAX_POST) {
                body += queue.front(); body += '\n'; queue.pop_front();
            }
        }
        if (body.empty()) continue;
        const auto r = net::post(url, body, {{"Content-Type", "text/plain; charset=utf-8"}, {"X-Device", device}});
        if (r.status < 200 || r.status >= 300) {
            { std::lock_guard<std::mutex> lock(mutex); ++failedPostCount; }
            __android_log_print(ANDROID_LOG_WARN, "iosmapscore", "log upload failed status=%ld %s", r.status, r.error.c_str());
        }
    }
}
}  // namespace

void start(const std::string& u, const std::string& d, const std::string& b) {
    std::lock_guard<std::mutex> lock(mutex);
    if (started) return;
    started = true; url = u; device = d; build = b;
    if (!url.empty()) std::thread(uploader).detach();
}

void log(const char* format, ...) {
    char text[MAX_LINE];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    __android_log_print(ANDROID_LOG_INFO, "iosmapscore", "%s", text);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> lock(mutex);
    if (url.empty()) return;
    if (queue.size() >= MAX_LINES) { queue.pop_front(); ++droppedLines; }
    queue.push_back("core " + build + " t=" + std::to_string(ms) + " " + text);
}

unsigned long long dropped() { std::lock_guard<std::mutex> lock(mutex); return droppedLines; }
unsigned long long failedPosts() { std::lock_guard<std::mutex> lock(mutex); return failedPostCount; }
}  // namespace iosmaps::core::diag
