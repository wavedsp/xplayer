#pragma once
#include <gio/gio.h>

namespace xplayer {
// Thread-safe cancellation shared between the UI and a worker thread.
class Cancellation {
public:
    Cancellation() : cancellable_(g_cancellable_new()) {}
    ~Cancellation() { g_object_unref(cancellable_); }
    Cancellation(const Cancellation&) = delete;
    Cancellation& operator=(const Cancellation&) = delete;
    void cancel() { g_cancellable_cancel(cancellable_); }
    bool cancelled() const { return g_cancellable_is_cancelled(cancellable_); }
    GCancellable* get() const { return cancellable_; }

private:
    GCancellable* cancellable_;
};
} // namespace xplayer
