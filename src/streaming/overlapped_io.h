#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace sr::detail {

enum class OverlappedCompletionKind {
    Completed,
    Cancelled,
    Failed,
};

struct OverlappedCompletion {
    OverlappedCompletionKind kind = OverlappedCompletionKind::Failed;
    DWORD bytes = 0;
    DWORD error = ERROR_SUCCESS;
};

// CancelIoEx only requests cancellation. Always reap the request before the
// caller releases the OVERLAPPED, its event, or its buffers. ERROR_NOT_FOUND
// means the request may have won the completion race, so it is reaped too.
inline OverlappedCompletion cancel_and_reap(HANDLE file, OVERLAPPED& operation) noexcept {
    (void)CancelIoEx(file, &operation);

    DWORD bytes = 0;
    if (GetOverlappedResult(file, &operation, &bytes, TRUE)) {
        return {OverlappedCompletionKind::Completed, bytes, ERROR_SUCCESS};
    }

    const DWORD error = GetLastError();
    if (error == ERROR_OPERATION_ABORTED) {
        return {OverlappedCompletionKind::Cancelled, bytes, error};
    }
    return {OverlappedCompletionKind::Failed, bytes, error};
}

} // namespace sr::detail
