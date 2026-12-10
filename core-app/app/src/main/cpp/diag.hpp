#pragma once
// diag — iOS Maps Core logging (2026-12-10). Every line goes to logcat (tag "iosmapscore") and, when an upload URL is set, into
// a bounded queue that a background thread POSTs (text/plain, X-Device header) to the box log collector every 2 s, so logs
// reach the developer with no user action. Bounds: 3000 queued lines (oldest dropped), 600 chars per line, 100 KB per POST.
#include <string>

namespace iosmaps::core::diag {
void start(const std::string& url, const std::string& device, const std::string& build);   // once; url empty = logcat only
void log(const char* format, ...) __attribute__((format(printf, 1, 2)));
}
