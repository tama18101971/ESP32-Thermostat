/**
 * atomic.h — state shared between the web layer and platform callbacks.
 *
 * ESP32 callbacks may run on a second FreeRTOS task and use std::atomic.
 * ESP8266 serializes web callbacks through loop(); its toolchain lacks the
 * libatomic compare/exchange helpers emitted for non-lock-free std::atomic.
 */
#ifndef TH_PORT_ATOMIC_H
#define TH_PORT_ATOMIC_H

#include "target.h"

#if defined(TH_PLATFORM_ESP8266)
namespace port {

template <typename T>
class Atomic {
public:
    constexpr explicit Atomic(T initial = T{}) : value_(initial) {}

    T load() const { return value_; }
    void store(T desired) { value_ = desired; }

    T exchange(T desired) {
        const T old = value_;
        value_ = desired;
        return old;
    }

    bool compare_exchange_strong(T& expected, T desired) {
        if (value_ == expected) {
            value_ = desired;
            return true;
        }
        expected = value_;
        return false;
    }

    operator T() const { return load(); }
    Atomic& operator=(T desired) {
        store(desired);
        return *this;
    }

private:
    T value_;
};

} // namespace port
#else
#include <atomic>
namespace port {
template <typename T>
using Atomic = std::atomic<T>;
} // namespace port
#endif

#endif // TH_PORT_ATOMIC_H
