module;

#include "_d3d12_module_prelude.h"
#include "d3d12_frame_calls.h"
#include <algorithm>
#include <atomic>
#include <dbghelp.h>
#include <cwchar>
#pragma comment(lib, "dbghelp.lib")

module mcdr.d3d12.device;

namespace d3d12_mc {
static std::atomic<int> gLogLevel{0};

static std::atomic<bool> gShutdownTraceAlways{true};

static std::mutex gMirrorMutex;
static std::string gConfiguredLogPath;
static FILE* gMirrorFile = nullptr;

static void mirrorLogToFile(const char* line) {
    const std::lock_guard<std::mutex> lock(gMirrorMutex);
    const char* path = !gConfiguredLogPath.empty() ? gConfiguredLogPath.c_str()
                                                  : std::getenv("DX12_NATIVE_LOG_FILE");
    if (path == nullptr || path[0] == '\0') return;
    if (gMirrorFile == nullptr) {
        gMirrorFile = std::fopen(path, "a");
        if (gMirrorFile == nullptr) return;
    }
    std::fprintf(gMirrorFile, "%s\n", line);
    std::fflush(gMirrorFile);
}

void setLogFile(const char* utf8Path) {
    const std::lock_guard<std::mutex> lock(gMirrorMutex);
    gConfiguredLogPath = (utf8Path != nullptr) ? utf8Path : "";
    if (gMirrorFile != nullptr) {
        std::fclose(gMirrorFile);
        gMirrorFile = nullptr;
    }
}

int formatLogPrefix(char* out, size_t outSize, const char* level, const char* logger) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    return std::snprintf(out, outSize, "[%02u%02u月%04u %02u:%02u:%02u.%03u] [thread-%lu/%s] [%s/]: ",
                         static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wMonth),
                         static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wHour),
                         static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
                         static_cast<unsigned>(st.wMilliseconds),
                         static_cast<unsigned long>(GetCurrentThreadId()), level, logger);
}

static void emitLogLine(const char* level, const char* line) {
    char full[2304];
    const int n = formatLogPrefix(full, sizeof(full), level, "dxr_mc");
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(full)) return;
    std::snprintf(full + n, sizeof(full) - static_cast<size_t>(n), "%s", line);
    std::fprintf(stderr, "%s\n", full);
    fflush(stderr);
    mirrorLogToFile(full);
}

void logFrameCallCounters() {
    const auto calls = collectFrameCalls();
    if (!calls) return;
    char line[180]{};
    std::snprintf(line, sizeof(line),
                  "D3D12 calls/frame (%u): push=%.2f copy=%.3f execute=%.2f barrier=%.2f committed=%.2f",
                  FrameCallAverages::sampleCount, (*calls)[FrameCall::PushDescriptors],
                  (*calls)[FrameCall::CopyDescriptors], (*calls)[FrameCall::ExecuteCommandLists],
                  (*calls)[FrameCall::ResourceBarrier], (*calls)[FrameCall::CreateCommittedResource]);
    emitLogLine("INFO", line);
    const auto count = [&](FrameCall call) { return (*calls)[call]; };
    const auto microseconds = [&](FrameCall call) { return count(call) / 1'000.0; };
    std::snprintf(line, sizeof(line),
                  "D3D12 commands/frame: lists=%.2f pass=%.2f draw=%.2f dispatch=%.2f indirect=%.2f",
                  count(FrameCall::CommandLists), count(FrameCall::RenderPasses), count(FrameCall::Draws),
                  count(FrameCall::Dispatches), count(FrameCall::IndirectCalls));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line),
                  "D3D12 state/frame: barriers=%.2f pipeline=%.2f bind=%.2f heaps=%.2f",
                  count(FrameCall::BarrierEntries), count(FrameCall::PipelineBinds), count(FrameCall::ResourceBinds),
                  count(FrameCall::DescriptorHeaps));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line),
                  "D3D12 descriptors/frame: writes=%.2f copies=%.2f transient=%.2f",
                  count(FrameCall::DescriptorWrites), count(FrameCall::DescriptorCopies),
                  count(FrameCall::TransientDescriptorSlots));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 pipeline refs/frame: retained=%.2f released=%.2f",
                  count(FrameCall::PipelineRetains), count(FrameCall::PipelineReleases));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 replay/frame: %.2f calls, %.2f bytes, %.2f batches, %.2f us",
                  count(FrameCall::ReplayCalls), count(FrameCall::ReplayBytes), count(FrameCall::DrawRunBatches),
                  microseconds(FrameCall::ReplayNanos));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 submit us/frame: record=%.2f lock=%.2f wait=%.2f",
                  microseconds(FrameCall::SubmitNanos), microseconds(FrameCall::SubmitLockNanos),
                  microseconds(FrameCall::SubmitWaitNanos));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 begin us/frame: lists=%.2f passes=%.2f",
                  microseconds(FrameCall::BeginCommandListNanos), microseconds(FrameCall::BeginRenderPassNanos));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 fence wait us/frame: graphics=%.2f context=%.2f",
                  microseconds(FrameCall::QueueFenceWaitNanos), microseconds(FrameCall::ContextFenceWaitNanos));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 surface us/frame: acquire=%.2f pending=%.2f settle=%.2f",
                  microseconds(FrameCall::AcquireNanos), microseconds(FrameCall::PendingPresentWaitNanos),
                  microseconds(FrameCall::SettlePresentWaitNanos));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 Present us/frame: same=%.2f hybrid=%.2f throttle=%.2f",
                  microseconds(FrameCall::PresentNanos), microseconds(FrameCall::HybridPresentNanos),
                  microseconds(FrameCall::HybridThrottleNanos));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 back buffer wait us/frame: same=%.2f hybrid=%.2f",
                  microseconds(FrameCall::AcquireSameAdapterFenceNanos),
                  microseconds(FrameCall::AcquireHybridFenceNanos));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 hybrid queue waits/frame: %.2f", count(FrameCall::HybridQueueWaits));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 buffer copy bytes/frame: upload=%.2f device=%.2f readback=%.2f",
                  count(FrameCall::CopyUploadBufferBytes), count(FrameCall::CopyDeviceBufferBytes),
                  count(FrameCall::CopyReadbackBufferBytes));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 buffer copies/frame: upload=%.2f device=%.2f readback=%.2f",
                  count(FrameCall::CopyUploadBufferRegions), count(FrameCall::CopyDeviceBufferRegions),
                  count(FrameCall::CopyReadbackBufferRegions));
    emitLogLine("INFO", line);
    std::snprintf(line, sizeof(line), "D3D12 texture copies/frame: upload=%.2f device=%.2f readback=%.2f",
                  count(FrameCall::CopyFromUploadBufferToTexture), count(FrameCall::CopyTextureToDeviceBuffer) +
                  count(FrameCall::CopyFromDeviceBufferToTexture) + count(FrameCall::CopyTextureToTexture),
                  count(FrameCall::CopyTextureToReadback));
    emitLogLine("INFO", line);
}

void dbgLog(const char* fmt, ...) {
    if (nativeLogLevel() < 1) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    emitLogLine("WARN", line);
}
void dbgLogError(const char* fmt, ...) {
    if (nativeLogLevel() < 0) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    emitLogLine("ERROR", line);
}
void dbgLogWarn(const char* fmt, ...) {
    if (nativeLogLevel() < 1) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    emitLogLine("WARN", line);
}
void dbgLogInfo(const char* fmt, ...) {
    if (nativeLogLevel() < 2) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    emitLogLine("INFO", line);
}
void dbgLogProgress(const char* fmt, ...) {
    if (!gShutdownTraceAlways.load(std::memory_order_relaxed) && nativeLogLevel() < 2) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    emitLogLine("INFO", line);
}
void dbgLogDebug(const char* fmt, ...) {
    if (nativeLogLevel() < 3) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    emitLogLine("DEBUG", line);
}
void setLogLevel(int level) { gLogLevel.store(std::clamp(level, 0, 3), std::memory_order_relaxed); }
void setShutdownTraceAlways(bool always) { gShutdownTraceAlways.store(always, std::memory_order_relaxed); }

static DWORD gInfoQueueCookie = 0;
static void CALLBACK dx12DebugMessageCallback(D3D12_MESSAGE_CATEGORY,
                                              D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                                              LPCSTR description, void*) {
    static const char* kSev[] = {"CORRUPTION", "ERROR", "WARNING", "INFO", "MESSAGE"};
    const int si = static_cast<int>(severity);
    const char* sevName = (si >= 0 && si <= 4) ? kSev[si] : "?";
    const char* text = description ? description : "(null)";
    if (si <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) {
        dbgLogError("D3D12 %s #%d: %s", sevName, static_cast<int>(id), text);
    } else if (si == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
        dbgLogWarn("D3D12 %s #%d: %s", sevName, static_cast<int>(id), text);
    } else {
        dbgLogInfo("D3D12 %s #%d: %s", sevName, static_cast<int>(id), text);
    }
}

namespace {

bool gCrashSymbolsReady = false;
HMODULE gCrashOwnModule = nullptr;

void prepareCrashSymbols(HMODULE ownModule) {
    if (ownModule == nullptr) return;
    char imagePath[MAX_PATH] = {};
    if (::GetModuleFileNameA(ownModule, imagePath, MAX_PATH) == 0) return;
    std::string searchPath(imagePath);
    const size_t slash = searchPath.find_last_of("\\/");
    if (slash == std::string::npos) return;
    searchPath.resize(slash);
    ::SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    HANDLE process = ::GetCurrentProcess();
    if (!::SymInitialize(process, searchPath.c_str(), FALSE)) return;
    if (::SymLoadModuleEx(process, nullptr, imagePath, nullptr,
                          reinterpret_cast<DWORD64>(ownModule), 0, nullptr, 0) == 0) {
        return;
    }
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256] = {};
    auto* info = reinterpret_cast<SYMBOL_INFO*>(storage);
    info->SizeOfStruct = sizeof(SYMBOL_INFO);
    info->MaxNameLen = 255;
    DWORD64 displacement = 0;
    gCrashSymbolsReady = ::SymFromAddr(process, reinterpret_cast<DWORD64>(reinterpret_cast<void*>(&prepareCrashSymbols)),
                                       &displacement, info) != FALSE;
}

bool describeOwnFrame(void* address, char* text, size_t cap) {
    if (!gCrashSymbolsReady) return false;
    HANDLE process = ::GetCurrentProcess();
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256] = {};
    auto* info = reinterpret_cast<SYMBOL_INFO*>(storage);
    info->SizeOfStruct = sizeof(SYMBOL_INFO);
    info->MaxNameLen = 255;
    DWORD64 displacement = 0;
    const DWORD64 addr = reinterpret_cast<DWORD64>(address);
    if (!::SymFromAddr(process, addr, &displacement, info)) return false;
    IMAGEHLP_LINE64 line{};
    line.SizeOfStruct = sizeof(line);
    DWORD lineDisplacement = 0;
    if (::SymGetLineFromAddr64(process, addr, &lineDisplacement, &line) && line.FileName != nullptr) {
        const char* file = line.FileName;
        for (const char* p = line.FileName; *p; ++p) {
            if (*p == '\\' || *p == '/') file = p + 1;
        }
        std::snprintf(text, cap, "%s:%lu %s+0x%llx", file,
                      static_cast<unsigned long>(line.LineNumber), info->Name,
                      static_cast<unsigned long long>(displacement));
        return true;
    }
    std::snprintf(text, cap, "%s+0x%llx", info->Name, static_cast<unsigned long long>(displacement));
    return true;
}

}

static LONG WINAPI dx12CrashFilter(EXCEPTION_POINTERS* ep) {
    if (ep != nullptr && ep->ExceptionRecord != nullptr) {
        EXCEPTION_RECORD* rec = ep->ExceptionRecord;
        char modPath[MAX_PATH] = "<unknown>";
        HMODULE mod = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                   | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(rec->ExceptionAddress), &mod)) {
            GetModuleFileNameA(mod, modPath, MAX_PATH);
        }
        std::fprintf(stderr, "FATAL native exception code=0x%08X addr=%p tid=%lu module=%s\n",
                     static_cast<unsigned>(rec->ExceptionCode), rec->ExceptionAddress,
                     static_cast<unsigned long>(GetCurrentThreadId()), modPath);
        dumpPendingDeleteCrashContext();
        if (deviceContext().device) {
            std::fprintf(stderr, "FATAL deviceRemovedReason=0x%08X\n",
                         static_cast<unsigned>(deviceContext().device->GetDeviceRemovedReason()));
        }
        void* frames[48];
        USHORT nframes = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
        std::fprintf(stderr, "FATAL backtrace: %u frames\n", static_cast<unsigned>(nframes));
        for (USHORT i = 0; i < nframes; ++i) {
            HMODULE fm = nullptr;
            char fpath[MAX_PATH] = "<unknown>";
            unsigned long long rva = 0;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                       | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(frames[i]), &fm)) {
                GetModuleFileNameA(fm, fpath, MAX_PATH);
                rva = static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i])
                                                      - reinterpret_cast<uintptr_t>(fm));
            }
            const char* fb = fpath;
            for (const char* p = fpath; *p; ++p) {
                if (*p == '\\' || *p == '/') fb = p + 1;
            }
            char sym[512] = {};
            if (fm != nullptr && fm == gCrashOwnModule
                && describeOwnFrame(frames[i], sym, sizeof(sym))) {
                std::fprintf(stderr, "  [%02u] %s\n", static_cast<unsigned>(i), sym);
            } else {
                std::fprintf(stderr, "  [%02u] %s+0x%llx\n", static_cast<unsigned>(i), fb, rva);
            }
        }
        std::fflush(stderr);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void installCrashHandlerOnce() {
    static bool installed = false;
    if (installed) return;
    installed = true;
    if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                 | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCSTR>(reinterpret_cast<void*>(&dx12CrashFilter)), &gCrashOwnModule)) {
        prepareCrashSymbols(gCrashOwnModule);
    }
    SetUnhandledExceptionFilter(reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(reinterpret_cast<void*>(&dx12CrashFilter)));
}

int nativeLogLevel() { return gLogLevel.load(std::memory_order_relaxed); }

void registerDebugMessageCallback(ID3D12InfoQueue1* queue) {
    if (FAILED(queue->RegisterMessageCallback(&dx12DebugMessageCallback,
                                             D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr,
                                             &gInfoQueueCookie))) {
        dbgLogError("infoQueue: RegisterMessageCallback failed");
    } else {
        dbgLogInfo("infoQueue: message callback registered cookie=%lu",
                   static_cast<unsigned long>(gInfoQueueCookie));
    }
}

}
