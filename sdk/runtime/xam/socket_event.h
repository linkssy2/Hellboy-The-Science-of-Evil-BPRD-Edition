#pragma once

#include "kernel/kernel.h"

namespace xam {

// The socket owns the read check. Closing or reassigning it disarms its old event,
// and the check obtains the socket by guest identity, never a recycled host descriptor.
struct SocketEvent final : kernel::Object {
    using ReadCheck = std::function<bool()>;
    SocketEvent() : Object(kernel::ObjType::Event) { notification = true; }

    void Select(const std::shared_ptr<ReadCheck>& read) {
        std::lock_guard lock(mutex);
        check = read;
        kernel::ResetEvent(*this);
    }

    std::shared_ptr<ReadCheck> Reader() {
        std::lock_guard lock(mutex);
        return check.lock();
    }

private:
    std::mutex mutex;
    std::weak_ptr<ReadCheck> check;
};

}  // namespace xam
