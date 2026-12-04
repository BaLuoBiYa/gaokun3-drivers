#pragma once
#include <cerrno>
#include <cstring>
#include <iostream>
#include <sstream>

namespace android::base {

enum LogSeverity { VERBOSE, DEBUG, INFO, WARNING, ERROR, FATAL };

class LogStream {
  public:
    LogStream(const char* level, bool with_errno) : level_(level), err_(with_errno ? errno : 0), with_errno_(with_errno) {}
    ~LogStream() {
        std::cerr << "[" << level_ << "] " << ss_.str();
        if (with_errno_) std::cerr << ": " << std::strerror(err_) << " (" << err_ << ")";
        std::cerr << std::endl;
    }
    template <typename T>
    LogStream& operator<<(const T& v) {
        ss_ << v;
        return *this;
    }
  private:
    const char* level_;
    int err_;
    bool with_errno_;
    std::ostringstream ss_;
};

} // namespace android::base

#define LOG(severity) ::android::base::LogStream(#severity, false)
#define PLOG(severity) ::android::base::LogStream(#severity, true)
