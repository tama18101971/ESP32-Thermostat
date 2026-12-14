#pragma once

#include <stddef.h>
#include <string.h>

namespace th::ota {

// Local HEAD responses use a fixed Content-Length. Ignore unrelated long
// headers without buffering the complete response on the probe task stack.
class ProbeHeaders {
public:
    void push(char c) {
        if (complete_) return;
        if (c != '\n') {
            if (used_ < sizeof(line_) - 1) line_[used_++] = c;
            else overflow_ = true;
            return;
        }
        if (!used_ || line_[used_ - 1] != '\r') {
            if (!overflow_) invalid_ = true;
        } else if (!overflow_) {
            line_[--used_] = 0;
            if (!used_) complete_ = true;
            else if (first_) statusOk_ = !strncmp(line_, "HTTP/1.1 200 ", 13);
            else if (!strncasecmp(line_, "Content-Length:", 15)) {
                if (lengthOk_) invalid_ = true;
                const char* p = line_ + 15;
                while (*p == ' ' || *p == '\t') ++p;
                for (; *p; ++p) {
                    if (*p < '0' || *p > '9') invalid_ = true;
                    if (*p != '0') lengthOk_ = true;
                }
                if (!lengthOk_) invalid_ = true;
            }
        }
        used_ = 0;
        overflow_ = first_ = false;
    }

    bool complete() const { return complete_; }
    bool healthy() const { return complete_ && statusOk_ && lengthOk_ && !invalid_; }

private:
    char line_[64]{};
    size_t used_ = 0;
    bool overflow_ = false, first_ = true, complete_ = false;
    bool statusOk_ = false, lengthOk_ = false, invalid_ = false;
};

} // namespace th::ota
