#include "core/ThreadAffinity.h"

#include <atomic>
#include <mutex>

namespace ar::core {
namespace {

std::mutex g_mainThreadMutex;
bool g_mainThreadSet = false;
std::thread::id g_mainThreadId{};

} // namespace

void setMainThread() noexcept {
    std::scoped_lock lock(g_mainThreadMutex);
    g_mainThreadId = std::this_thread::get_id();
    g_mainThreadSet = true;
}

bool isMainThread() noexcept {
    std::scoped_lock lock(g_mainThreadMutex);
    if (!g_mainThreadSet) {
        return true;
    }
    return g_mainThreadId == std::this_thread::get_id();
}

ThreadOwnerGuard::ThreadOwnerGuard() noexcept : m_ownerThread(std::this_thread::get_id()) {}

void ThreadOwnerGuard::bindToCurrentThread() noexcept {
    m_ownerThread = std::this_thread::get_id();
}

bool ThreadOwnerGuard::isOwnerThread() const noexcept {
    return m_ownerThread == std::this_thread::get_id();
}

} // namespace ar::core
