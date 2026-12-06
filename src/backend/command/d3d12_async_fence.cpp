module;

#include "_d3d12_module_prelude.h"
#include <cstdlib>
#include <process.h>

module mcdr.d3d12.async_fence;

import mcdr.error;

namespace d3d12_mc {

namespace {

UINT64 nowMsSteady() {
    using namespace std::chrono;
    return static_cast<UINT64>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::string hrText(HRESULT hr) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return std::string(buf);
}

}

AsyncFenceManager::~AsyncFenceManager() { shutdown(); }

mcdr::Result<void> AsyncFenceManager::init(ID3D12Device* device, ID3D12CommandQueue* queue) {
    if (!device || !queue) return mcdr::err("AsyncFenceManager::init", "device/queue is null");
    if (m_running.load()) return {};

    m_queue = queue;
    const HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence));
    if (FAILED(hr)) {
        m_queue.Reset();
        return mcdr::err("AsyncFenceManager::init", "CreateFence failed: " + hrText(hr));
    }
    m_wakeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_wakeEvent) {
        m_fence.Reset();
        m_queue.Reset();
        return mcdr::err("AsyncFenceManager::init", "CreateEventW failed");
    }
    m_running.store(true);
    m_monitorThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, [](void* owner) -> unsigned {
        static_cast<AsyncFenceManager*>(owner)->monitorThread();
        return 0;
    }, this, 0, nullptr));
    if (!m_monitorThread) {
        shutdown();
        return mcdr::err("AsyncFenceManager::init", "monitor thread creation failed");
    }
    return {};
}

bool AsyncFenceManager::signal(UINT64 fenceValue) {
    if (!m_fence || !m_queue) return false;
    return SUCCEEDED(m_queue->Signal(m_fence.Get(), fenceValue));
}

UINT64 AsyncFenceManager::completedValue() const { return m_fence ? m_fence->GetCompletedValue() : 0; }

bool AsyncFenceManager::isFenceComplete(UINT64 fenceValue) const {
    return m_fence && m_fence->GetCompletedValue() >= fenceValue;
}

void AsyncFenceManager::wakeMonitor() {
    if (m_wakeEvent) SetEvent(m_wakeEvent);
}

void AsyncFenceManager::registerCallback(UINT64 fenceValue, FenceCallback callback) {
    registerCallback(fenceValue, std::move(callback), 0);
}

void AsyncFenceManager::registerCallback(UINT64 fenceValue, FenceCallback callback, UINT64 timeoutMs) {
    if (!callback) return;

    {
        std::lock_guard<std::mutex> lk(m_statsMutex);
        ++m_stats.totalCallbacks;
    }

    if (isFenceComplete(fenceValue)) {
        {
            std::lock_guard<std::mutex> lk(m_statsMutex);
            ++m_stats.completedCallbacks;
        }
        callback(fenceValue, true);
        return;
    }
    if (!m_running.load()) {
        callback(fenceValue, false);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        PendingCallback p;
        p.fenceValue = fenceValue;
        p.callback = std::move(callback);
        p.timeoutMs = timeoutMs;
        p.startTimeMs = nowMsSteady();
        m_pending[fenceValue] = std::move(p);
    }
    wakeMonitor();
}

void AsyncFenceManager::unregisterCallback(UINT64 fenceValue) {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_pending.erase(fenceValue);
}

bool AsyncFenceManager::waitFence(UINT64 fenceValue, UINT64 timeoutMs) {
    if (!m_fence) return false;
    if (isFenceComplete(fenceValue)) return true;

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return false;
    if (FAILED(m_fence->SetEventOnCompletion(fenceValue, ev))) {
        CloseHandle(ev);
        return false;
    }
    DWORD ms = timeoutMs == 0
                   ? INFINITE
                   : (timeoutMs > 0xFFFFFFF0ULL ? 0xFFFFFFF0ULL : static_cast<DWORD>(timeoutMs));
    DWORD r = WaitForSingleObject(ev, ms);
    CloseHandle(ev);
    return r == WAIT_OBJECT_0;
}

void AsyncFenceManager::processCompletedFences() {
    struct Completed {
        UINT64 value = 0;
        FenceCallback callback;
        bool success = false;
        UINT64 waitedUs = 0;
    };
    std::vector<Completed> toInvoke;

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        const UINT64 completed = m_fence ? m_fence->GetCompletedValue() : 0;
        const UINT64 now = nowMsSteady();
        for (auto it = m_pending.begin(); it != m_pending.end();) {
            const bool done = completed >= it->first;
            const bool timedOut =
                it->second.timeoutMs > 0 && (now - it->second.startTimeMs) >= it->second.timeoutMs;
            if (done || timedOut) {
                Completed c;
                c.value = it->first;
                c.callback = std::move(it->second.callback);
                c.success = done;
                c.waitedUs = (now - it->second.startTimeMs) * 1000ULL;
                toInvoke.push_back(std::move(c));
                it = m_pending.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (!toInvoke.empty()) {
        std::lock_guard<std::mutex> lk(m_statsMutex);
        for (const Completed& c : toInvoke) {
            ++m_stats.completedCallbacks;
            if (!c.success) ++m_stats.timedOutCallbacks;
            m_stats.avgWaitTimeUs = (m_stats.avgWaitTimeUs + c.waitedUs) / 2;
        }
    }
    for (Completed& c : toInvoke) {
        if (c.callback) c.callback(c.value, c.success);
    }
}

void AsyncFenceManager::monitorThread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    while (m_running.load()) {
        UINT64 minValue = UINT64_MAX;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            for (const auto& p : m_pending) {
                if (p.first < minValue) minValue = p.first;
            }
        }

        if (minValue == UINT64_MAX) {
            WaitForSingleObject(m_wakeEvent, 100);
            ResetEvent(m_wakeEvent);
            continue;
        }

        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (FAILED(m_fence->SetEventOnCompletion(minValue, ev))) {
            CloseHandle(ev);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        HANDLE handles[2] = {ev, m_wakeEvent};
        DWORD r = WaitForMultipleObjects(2, handles, FALSE, 100);
        CloseHandle(ev);

        if (r == WAIT_OBJECT_0) {
            processCompletedFences();
        } else if (r == WAIT_OBJECT_0 + 1) {
            ResetEvent(m_wakeEvent);
        }
    }
}

AsyncFenceManager::Stats AsyncFenceManager::getStats() const {
    Stats s;
    {
        std::lock_guard<std::mutex> lk(m_statsMutex);
        s = m_stats;
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        s.pendingCallbacks = m_pending.size();
    }
    return s;
}

void AsyncFenceManager::shutdown() {
    if (!m_running.exchange(false)) return;
    wakeMonitor();
    if (m_monitorThread) {
        if (WaitForSingleObject(m_monitorThread, INFINITE) != WAIT_OBJECT_0) std::abort();
        CloseHandle(m_monitorThread);
        m_monitorThread = nullptr;
    }

    std::vector<PendingCallback> remaining;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        remaining.reserve(m_pending.size());
        for (auto& p : m_pending)
            remaining.push_back(std::move(p.second));
        m_pending.clear();
    }
    for (PendingCallback& p : remaining) {
        if (p.callback) p.callback(p.fenceValue, false);
    }

    if (m_wakeEvent) {
        CloseHandle(m_wakeEvent);
        m_wakeEvent = nullptr;
    }
    m_fence.Reset();
    m_queue.Reset();
}

}