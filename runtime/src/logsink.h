// Session log file: Download/PocketHeroes-arm64/ph_<date>_<time>.txt
#pragma once
#include <string>

namespace rt {
// env: JNIEnv* on Android (may be null on host). Safe to call once, early.
void logsink_init(void* env);
void logsink_line(const char* line);       // append one line (newline added)
void logsink_from_rtlog(const char* msg);  // rt::log tee (skipped when logcat capture is active)
void logsink_fatal(const char* msg);       // crash info: written directly and synced
void logsink_perf_frame(double ms);        // frame-time statistics
const std::string& logsink_location();
// Download/PocketHeroes-arm64/settings.txt  (key = value). Env var PHRT_<KEY> overrides.
std::string setting(const char* key, const char* def);
}  // namespace rt
