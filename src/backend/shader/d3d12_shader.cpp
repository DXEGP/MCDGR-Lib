module;

#include "_d3d12_module_prelude.h"
#include <bcrypt.h>
#include <algorithm>
#include <limits>
#include <charconv>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#if __has_include(<dxcapi.h>)
#include <dxcapi.h>
#include <d3d12shader.h>
#define MCDR_HAVE_DXCAPI 1
#else
#define MCDR_HAVE_DXCAPI 0
#endif

module mcdr.d3d12.device;

import mcdr.error;

namespace d3d12_mc {
namespace {

HMODULE shaderModule() {
    static const auto module = [] {
        static constexpr wchar_t moduleAnchor = L'\0';
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                &moduleAnchor, &self)) return static_cast<HMODULE>(nullptr);
        return self;
    }();
    return module;
}

mcdr::Result<std::string_view> loadHlslResource(const wchar_t* shader) {
    const auto module = shaderModule();
    const auto resource = module ? FindResourceW(module, shader, RT_RCDATA) : nullptr;
    const auto loaded = resource ? LoadResource(module, resource) : nullptr;
    const auto* bytes = loaded ? static_cast<const char*>(LockResource(loaded)) : nullptr;
    const auto size = resource ? SizeofResource(module, resource) : 0;
    if (!bytes || size == 0)
        return mcdr::err("loadHlslResource", "Missing HLSL resource " + backendWideToUtf8(shader));
    return std::string_view(bytes, size);
}

#if MCDR_HAVE_DXCAPI

using PFN_DxcCreateInstance = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID);

std::string hexHr(HRESULT hr) {
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return buf;
}

std::wstring moduleDirectory() {
    const auto self = shaderModule();
    if (!self) return {};
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
    if (n == 0 || n >= path.size()) {
        return std::wstring();
    }
    path.resize(n);
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

using DxcBinaryDigest = std::array<uint8_t, 32>;
using DxcFingerprint = std::array<DxcBinaryDigest, 2>;

bool readDxcBinaryDigest(HANDLE file, DxcBinaryDigest& digest) {
    LARGE_INTEGER size{};
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) ||
        size.QuadPart <= 0 || size.QuadPart > static_cast<LONGLONG>((std::numeric_limits<ULONG>::max)())) return false;
    const std::unique_ptr<void, decltype(&CloseHandle)> mapping(
        CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr), CloseHandle);
    if (!mapping) return false;
    const std::unique_ptr<const void, decltype(&UnmapViewOfFile)> contents(
        MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0), UnmapViewOfFile);
    if (!contents) return false;

    return BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                      static_cast<PUCHAR>(const_cast<void*>(contents.get())), static_cast<ULONG>(size.QuadPart),
                      digest.data(), static_cast<ULONG>(digest.size())) == 0;
}

struct DxcRuntime {
    DxcRuntime() = default;
    DxcRuntime(const DxcRuntime&) = delete;
    DxcRuntime& operator=(const DxcRuntime&) = delete;

    ~DxcRuntime() {
        compiler.Reset();
        utils.Reset();
        if (compilerModule) FreeLibrary(compilerModule);
        if (validatorModule) FreeLibrary(validatorModule);
    }

    HMODULE validatorModule = nullptr;
    HMODULE compilerModule = nullptr;
    PFN_DxcCreateInstance createInstance = nullptr;
    mutable std::mutex interfacesMutex;
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    std::wstring directory;
    std::string path;
    std::string note;
    std::optional<DxcFingerprint> fingerprint;
};

const DxcRuntime& dxcRuntime() {
    static const auto* runtime = [] {
        auto result = std::make_unique<DxcRuntime>();
        result->directory = moduleDirectory();
        if (result->directory.empty()) {
            result->note = "MCDR.dll directory unavailable";
            return result;
        }
        const std::wstring compilerPath = result->directory + L"\\dxcompiler.dll";
        const std::wstring validatorPath = result->directory + L"\\dxil.dll";
        result->path = backendWideToUtf8(compilerPath);
        // Hold both files through LoadLibrary so extraction cannot replace the bytes being fingerprinted.
        const auto openBinary = [](const std::wstring& path) {
            const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            return std::unique_ptr<void, decltype(&CloseHandle)>(
                file == INVALID_HANDLE_VALUE ? nullptr : file, CloseHandle);
        };
        const auto compilerFile = openBinary(compilerPath);
        const auto validatorFile = openBinary(validatorPath);
        constexpr DWORD loadFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
        result->validatorModule = LoadLibraryExW(validatorPath.c_str(), nullptr, loadFlags);
        if (!result->validatorModule) {
            result->note = "dxil.dll beside MCDR.dll failed to load (" + std::to_string(GetLastError()) + ")";
            return result;
        }
        result->compilerModule = LoadLibraryExW(compilerPath.c_str(), nullptr, loadFlags);
        if (!result->compilerModule) {
            result->note = "dxcompiler.dll beside MCDR.dll failed to load (" + std::to_string(GetLastError())
                           + ")";
            return result;
        }
        result->createInstance = reinterpret_cast<PFN_DxcCreateInstance>(
            GetProcAddress(result->compilerModule, "DxcCreateInstance"));
        if (!result->createInstance) {
            result->note = "DXC creation export missing";
            return result;
        }
        if (FAILED(result->createInstance(CLSID_DxcUtils, IID_PPV_ARGS(&result->utils))) || !result->utils ||
            FAILED(result->createInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&result->compiler))) || !result->
            compiler) {
            result->note = "DXC compiler interfaces unavailable";
            return result;
        }
        DxcFingerprint fingerprint{};
        if (compilerFile && validatorFile && readDxcBinaryDigest(compilerFile.get(), fingerprint[0]) &&
            readDxcBinaryDigest(validatorFile.get(), fingerprint[1])) {
            result->fingerprint = fingerprint;
        }
        result->note = "Bundled DXC compiler interfaces available";
        return result;
    }().release();
    return *runtime;
}

std::wstring toWide(const std::string& s) {
    if (s.empty()) {
        return std::wstring();
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return std::wstring();
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

mcdr::Result<void> compileWithDxc(IDxcUtils* utils, IDxcCompiler3* compiler, const char* source,
                                  size_t sourceLen, const std::string& entry, const std::string& target,
                                  std::vector<uint8_t>& outDxil) {
    ComPtr<IDxcBlobEncoding> srcBlob;
    if (FAILED(utils->CreateBlobFromPinned(source, static_cast<UINT32>(sourceLen), DXC_CP_UTF8,
        &srcBlob))) {
        return mcdr::err("compileWithDxc", "CreateBlobFromPinned failed");
    }
    DxcBuffer buffer{};
    buffer.Ptr = srcBlob->GetBufferPointer();
    buffer.Size = srcBlob->GetBufferSize();
    buffer.Encoding = DXC_CP_UTF8;

    const std::wstring targetW = toWide(target);
    const std::wstring entryW = toWide(entry);
    std::vector<const wchar_t*> args{L"-T", targetW.c_str(), L"-HV", L"2018", L"-O3"};
    if (!target.starts_with("lib_")) {
        args.push_back(L"-E");
        args.push_back(entryW.c_str());
    }
    ComPtr<IDxcResult> result;
    const HRESULT hr =
        compiler->Compile(&buffer, args.data(), static_cast<UINT32>(args.size()), nullptr,
                          IID_PPV_ARGS(&result));
    if (FAILED(hr) || !result) {
        return mcdr::err("compileWithDxc", "IDxcCompiler3::Compile entry failed hr=" + hexHr(hr));
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) {
        ComPtr<IDxcBlobEncoding> errBlob;
        std::string dxcError;
        if (SUCCEEDED(result->GetErrorBuffer(&errBlob)) && errBlob) {
            dxcError.assign(static_cast<const char*>(errBlob->GetBufferPointer()),
                            errBlob->GetBufferSize());
        } else {
            dxcError = "DXC compile failed hr=" + hexHr(status);
        }
        return mcdr::err("compileWithDxc", std::move(dxcError));
    }
    ComPtr<IDxcBlob> object;
    if (FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) || !object) {
        return mcdr::err("compileWithDxc", "DXC produced no DXIL object");
    }
    const auto* bytes = static_cast<const uint8_t*>(object->GetBufferPointer());
    outDxil.assign(bytes, bytes + object->GetBufferSize());
    return {};
}

std::wstring dxilCacheDirectory(const std::wstring& directory) {
    if (const char* env = std::getenv("MCDR_DXIL_CACHE_DIR")) {
        if (env[0] != '\0') return toWide(env);
    }
    return directory + L"\\MCDR_dxil_cache";
}

uint64_t fnv1a64(const void* data, size_t len, uint64_t h = 1469598103934665603ull) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

constexpr size_t dxilHashDigits = 40;
constexpr DWORD maxCachedDxilBytes = 64u << 20;
constexpr uint64_t fileTimeSecond = 10'000'000;
constexpr uint64_t cacheRetention = 7 * 24 * 60 * 60 * fileTimeSecond;
constexpr uint64_t publicationGrace = 60 * fileTimeSecond;

std::string dxilSha1(const std::vector<uint8_t>& bytes) {
    if (bytes.empty() || bytes.size() > maxCachedDxilBytes) return {};
    std::array<uint8_t, dxilHashDigits / 2> digest{};
    if (BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, const_cast<uint8_t*>(bytes.data()),
                   static_cast<ULONG>(bytes.size()), digest.data(), static_cast<ULONG>(digest.size())) != 0) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string hash;
    hash.reserve(dxilHashDigits);
    for (const auto byte : digest) {
        hash += hex[byte >> 4];
        hash += hex[byte & 15];
    }
    return hash;
}

bool isDxilHash(std::string_view hash) {
    return hash.size() == dxilHashDigits && std::ranges::all_of(hash, [](char digit) {
        return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
    });
}

std::optional<std::string> readDxilReference(const std::wstring& path, bool accessed) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | (accessed ? FILE_WRITE_ATTRIBUTES : 0),
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    std::array<char, dxilHashDigits + 1> buffer{};
    DWORD read = 0;
    const bool loaded = ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) != FALSE;
    const bool valid = loaded && read == dxilHashDigits && isDxilHash({buffer.data(), read});
    if (valid && accessed) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        SetFileTime(file, nullptr, nullptr, &now);
    }
    CloseHandle(file);
    if (!loaded) return std::nullopt;
    return valid ? std::string(buffer.data(), read) : std::string();
}

bool dxilCacheLoad(const std::wstring& path, std::vector<uint8_t>& out, std::string_view hash = {}) {
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size) || size.QuadPart <= 0 || size.QuadPart > maxCachedDxilBytes) {
        CloseHandle(f);
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &read, nullptr);
    bool validContainer = false;
    if (ok && static_cast<size_t>(read) == out.size() && out.size() >= 32 &&
        std::memcmp(out.data(), "DXBC", 4) == 0) {
        uint32_t containerSize = 0;
        std::memcpy(&containerSize, out.data() + 24, sizeof(containerSize));
        validContainer = containerSize == out.size();
        uint32_t partCount = 0;
        std::memcpy(&partCount, out.data() + 28, sizeof(partCount));
        validContainer = validContainer && partCount != 0 && partCount <= (out.size() - 32) / 4;
        for (uint32_t part = 0; validContainer && part < partCount; ++part) {
            uint32_t offset = 0;
            std::memcpy(&offset, out.data() + 32 + static_cast<size_t>(part) * 4, sizeof(offset));
            validContainer = offset >= 32ull + static_cast<uint64_t>(partCount) * 4 &&
                             offset <= out.size() - 8;
            if (validContainer) {
                uint32_t length = 0;
                std::memcpy(&length, out.data() + offset + 4, sizeof(length));
                validContainer = length <= out.size() - offset - 8;
            }
        }
    }
    const bool valid = validContainer && (hash.empty() || dxilSha1(out) == hash);
    if (valid) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        SetFileTime(f, nullptr, nullptr, &now);
    }
    CloseHandle(f);
    if (!valid) {
        out.clear();
        return false;
    }
    return true;
}

bool loadDxilCacheEntry(const std::wstring& dir, const std::wstring& key, std::vector<uint8_t>& out) {
    const auto hash = readDxilReference(dir + L"\\" + key + L".ref", true);
    return hash && !hash->empty() &&
        dxilCacheLoad(dir + L"\\" + std::wstring(hash->begin(), hash->end()) + L".dxil", out, *hash);
}

bool publishCacheFile(const std::wstring& target, const void* bytes, DWORD size) {
    static std::atomic<uint64_t> serial{0};
    const std::wstring temporary = target + L"." + std::to_wstring(GetCurrentProcessId()) +
                                   L"." + std::to_wstring(serial.fetch_add(1)) + L".tmp";
    const HANDLE f = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                                 CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool complete = WriteFile(f, bytes, size, &written, nullptr) && written == size;
    CloseHandle(f);
    if (!complete || !MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}

void dxilCacheStore(const std::wstring& dir, const std::wstring& key, const std::vector<uint8_t>& dxil) {
    const auto hash = dxilSha1(dxil);
    if (hash.empty()) return;
    CreateDirectoryW(dir.c_str(), nullptr);
    const auto blob = dir + L"\\" + std::wstring(hash.begin(), hash.end()) + L".dxil";
    if (publishCacheFile(blob, dxil.data(), static_cast<DWORD>(dxil.size()))) {
        publishCacheFile(dir + L"\\" + key + L".ref", hash.data(), static_cast<DWORD>(hash.size()));
    }
}

uint64_t cacheTimestamp(FILETIME time) {
    return (uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
}

bool isLegacyCacheKey(std::wstring_view name) {
    return !name.empty() && name.size() <= 20 &&
        std::ranges::all_of(name, [](wchar_t digit) { return digit >= L'0' && digit <= L'9'; });
}

bool removeExpiredCacheFile(const std::wstring& path, uint64_t cutoff) {
    const HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | DELETE, 0,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_DISPOSITION_INFO disposition{TRUE};
    const bool removed = GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        cacheTimestamp(info.ftLastWriteTime) < cutoff &&
        SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    CloseHandle(file);
    return removed;
}

void pruneDxilCache(const std::wstring& dir) {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto timestamp = cacheTimestamp(now);
    const auto expired = timestamp - cacheRetention;
    const auto orphaned = timestamp - publicationGrace;
    WIN32_FIND_DATAW info{};
    const HANDLE search = FindFirstFileW((dir + L"\\*").c_str(), &info);
    if (search == INVALID_HANDLE_VALUE) return;
    std::unordered_set<std::wstring> referenced;
    std::vector<std::wstring> blobs;
    size_t removed = 0;
    bool complete = true;
    do {
        if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const std::wstring_view name(info.cFileName);
        const auto path = dir + L"\\" + std::wstring(name);
        const auto modified = cacheTimestamp(info.ftLastWriteTime);
        if (name.ends_with(L".ref") && isLegacyCacheKey(name.substr(0, name.size() - 4))) {
            if (modified < expired && removeExpiredCacheFile(path, expired)) continue;
            const auto hash = readDxilReference(path, false);
            if (!hash) {
                complete = false;
            } else if (!hash->empty()) {
                referenced.emplace(hash->begin(), hash->end());
            }
        } else if (name.ends_with(L".dxil")) {
            const auto stem = name.substr(0, name.size() - 5);
            if (isLegacyCacheKey(stem)) {
                if (modified < expired && removeExpiredCacheFile(path, expired)) ++removed;
            } else if (modified < orphaned && stem.size() == dxilHashDigits &&
                       std::ranges::all_of(stem, [](wchar_t digit) {
                           return (digit >= L'0' && digit <= L'9') || (digit >= L'a' && digit <= L'f');
                       })) {
                blobs.emplace_back(stem);
            }
        }
    } while (FindNextFileW(search, &info));
    complete = complete && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(search);
    if (complete) {
        for (const auto& blob : blobs) {
            if (!referenced.contains(blob) &&
                removeExpiredCacheFile(dir + L"\\" + blob + L".dxil", orphaned)) ++removed;
        }
    }
    if (removed != 0) dbgLogDebug("dxil: %zu unused files removed", removed);
}

void scheduleDxilCleanup(const std::wstring& dir) {
    struct Work {
        std::wstring directory;
        HMODULE module;
        std::atomic<ULONGLONG>& nextSweep;
    };
    static std::atomic<ULONGLONG> nextSweep{0};
    const auto now = GetTickCount64();
    auto next = nextSweep.load(std::memory_order_relaxed);
    if (now < next || !nextSweep.compare_exchange_strong(next, ULLONG_MAX, std::memory_order_relaxed)) return;
    HMODULE module = nullptr;
    static constexpr wchar_t callbackAnchor = L'\0';
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, &callbackAnchor, &module)) {
        auto* work = new Work{dir, module, nextSweep};
        if (TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE instance, void* context) {
            const std::unique_ptr<Work> job(static_cast<Work*>(context));
            FreeLibraryWhenCallbackReturns(instance, job->module);
            pruneDxilCache(job->directory);
            job->nextSweep.store(GetTickCount64() + 60'000, std::memory_order_relaxed);
        }, work, nullptr)) return;
        delete work;
        FreeLibrary(module);
    }
    nextSweep.store(now + 60'000, std::memory_order_relaxed);
}

#endif
}

void probeDxc(DeviceContext::Capabilities& caps) {
#if !MCDR_HAVE_DXCAPI
    caps.dxcNote = "built without <dxcapi.h>";
    (void)caps;
#else
    const auto& runtime = dxcRuntime();
    caps.dxcPath = runtime.path;
    caps.dxcNote = runtime.note;
    caps.dxcAvailable = runtime.utils && runtime.compiler;
    caps.dxcProfile = caps.dxcAvailable ? "ms_6_9" : "";
#endif
}

mcdr::Result<void> compileHlslToDxil(const std::string& source, const std::string& entry,
                                     const std::string& profile, std::vector<uint8_t>& outDxil) {
#if !MCDR_HAVE_DXCAPI
    (void)source;
    (void)entry;
    (void)profile;
    (void)outDxil;
    return mcdr::err("compileHlslToDxil", "compileHlslToDxil: built without <dxcapi.h>");
#else
    const auto& runtime = dxcRuntime();
    if (!runtime.utils || !runtime.compiler) {
        return mcdr::err("compileHlslToDxil", runtime.note);
    }
    if (source.empty()) {
        return mcdr::err("compileHlslToDxil", "compileHlslToDxil: empty HLSL source");
    }
    if (profile.empty()) {
        return mcdr::err("compileHlslToDxil", "compileHlslToDxil: empty profile");
    }
    const std::string entryName = profile.starts_with("lib_")
                                      ? std::string()
                                      : (entry.empty() ? std::string("main") : entry);
    const char* cacheEnv = std::getenv("MCDR_DXIL_CACHE");
    const bool cacheEnabled = runtime.fingerprint.has_value() && !(cacheEnv != nullptr && cacheEnv[0] == '0');
    const std::wstring cacheDir = cacheEnabled ? dxilCacheDirectory(runtime.directory) : std::wstring();
    std::wstring cacheKey;
    if (cacheEnabled) {
        constexpr char contract[] = "mcdr-dxc-cache-v4";
        uint64_t key = fnv1a64(contract, sizeof(contract));
        for (const auto& digest : *runtime.fingerprint) key = fnv1a64(digest.data(), digest.size(), key);
        const uint64_t profileLength = profile.size();
        key = fnv1a64(&profileLength, sizeof(profileLength), key);
        key = fnv1a64(profile.data(), profile.size(), key);
        const uint64_t entryLength = entryName.size();
        key = fnv1a64(&entryLength, sizeof(entryLength), key);
        key = fnv1a64(entryName.data(), entryName.size(), key);
        key = fnv1a64(source.data(), source.size(), key);
        cacheKey = std::to_wstring(key);
        if (loadDxilCacheEntry(cacheDir, cacheKey, outDxil)) {
            scheduleDxilCleanup(cacheDir);
            return {};
        }
    }
    {
        const std::lock_guard lock(runtime.interfacesMutex);
        // A competing caller may have published this entry while we waited for DXC.
        if (cacheEnabled && loadDxilCacheEntry(cacheDir, cacheKey, outDxil)) {
            scheduleDxilCleanup(cacheDir);
            return {};
        }
        const double compileStart = nowMs();
        auto compiled = compileWithDxc(runtime.utils.Get(), runtime.compiler.Get(), source.data(),
                                       source.size(), entryName, profile, outDxil);
        if (!compiled) return std::unexpected<mcdr::Error>(std::move(compiled.error()));
        dbgLogInfo("dxil: %s %s (%.0f ms)", profile.c_str(), entryName.empty() ? "-" : entryName.c_str(),
                   nowMs() - compileStart);
        if (cacheEnabled) dxilCacheStore(cacheDir, cacheKey, outDxil);
    }
    if (cacheEnabled) scheduleDxilCleanup(cacheDir);
    return {};
#endif
}

mcdr::Result<std::string> reflectShaderDxil(const void* dxil, int32_t dxilSize) {
    constexpr auto operation = "reflectShaderDxil";
#if !MCDR_HAVE_DXCAPI
    (void)dxil;
    (void)dxilSize;
    return mcdr::err(operation, "DXC headers unavailable");
#else
    const auto& runtime = dxcRuntime();
    if (!runtime.utils || !runtime.createInstance) return mcdr::err(operation, runtime.note);
    const std::lock_guard lock(runtime.interfacesMutex);

    ComPtr<IDxcBlobEncoding> blob;
    auto hr = runtime.utils->CreateBlobFromPinned(dxil, static_cast<UINT32>(dxilSize), DXC_CP_ACP, &blob);
    if (FAILED(hr)) return mcdr::err(operation, "DXIL blob creation failed (" + hexHr(hr) + ")");

    ComPtr<IDxcValidator> validator;
    hr = runtime.createInstance(CLSID_DxcValidator, IID_PPV_ARGS(&validator));
    if (FAILED(hr) || !validator) {
        return mcdr::err(operation, "DXIL validator unavailable (" + hexHr(hr) + ")");
    }
    ComPtr<IDxcOperationResult> validation;
    hr = validator->Validate(blob.Get(), DxcValidatorFlags_Default, &validation);
    if (FAILED(hr) || !validation) return mcdr::err(operation, "DXIL validation failed (" + hexHr(hr) + ")");
    HRESULT status = E_FAIL;
    hr = validation->GetStatus(&status);
    if (FAILED(hr) || FAILED(status)) {
        ComPtr<IDxcBlobEncoding> errors;
        if (SUCCEEDED(validation->GetErrorBuffer(&errors)) && errors && errors->GetBufferSize() > 0) {
            const auto* message = static_cast<const char*>(errors->GetBufferPointer());
            const std::string_view detail(message, errors->GetBufferSize());
            return mcdr::err(operation, std::string(detail.substr(0, detail.find('\0'))));
        }
        return mcdr::err(operation, "Invalid DXIL (" + hexHr(FAILED(hr) ? hr : status) + ")");
    }

    const DxcBuffer container{dxil, static_cast<size_t>(dxilSize), DXC_CP_ACP};
    void* part = nullptr;
    UINT32 partSize = 0;
    if (SUCCEEDED(runtime.utils->GetDxilContainerPart(&container, DXC_PART_ROOT_SIGNATURE, &part, &partSize))) {
        return mcdr::err(operation, "Embedded root signatures are not supported");
    }
    if (FAILED(runtime.utils->GetDxilContainerPart(&container, DXC_PART_DXIL, &part, &partSize))) {
        return mcdr::err(operation, "DXIL container has no program");
    }
    ComPtr<ID3D12ShaderReflection> reflection;
    hr = runtime.utils->CreateReflection(&container, IID_PPV_ARGS(&reflection));
    if (FAILED(hr) || !reflection) {
        return mcdr::err(operation, "DXIL reflection unavailable (" + hexHr(hr) + ")");
    }
    D3D12_SHADER_DESC shader{};
    hr = reflection->GetDesc(&shader);
    if (FAILED(hr)) return mcdr::err(operation, "DXIL program metadata unavailable (" + hexHr(hr) + ")");

    using Json = nlohmann::json;
    Json result{
        {"schema", 1},
        {"stage", D3D12_SHVER_GET_TYPE(shader.Version)},
        {"shaderModel", D3D12_SHVER_GET_MAJOR(shader.Version) * 10 + D3D12_SHVER_GET_MINOR(shader.Version)},
        {"instructionCount", shader.InstructionCount},
        {"textureInstructions", shader.TextureNormalInstructions + shader.TextureLoadInstructions +
                                shader.TextureCompInstructions + shader.TextureBiasInstructions +
                                shader.TextureGradientInstructions},
        {"inputs", Json::array()},
        {"outputs", Json::array()},
        {"resources", Json::array()},
        {"constantBuffers", Json::array()},
    };
    const auto signature = [&](UINT count, auto getParameter, Json& parameters) -> HRESULT {
        for (UINT index = 0; index < count; ++index) {
            D3D12_SIGNATURE_PARAMETER_DESC parameter{};
            const auto outcome = (reflection.Get()->*getParameter)(index, &parameter);
            if (FAILED(outcome)) return outcome;
            if (!parameter.SemanticName) return E_FAIL;
            parameters.push_back(Json{
                {"semantic", parameter.SemanticName}, {"index", parameter.SemanticIndex},
                {"register", parameter.Register == UINT_MAX ? -1 : static_cast<int>(parameter.Register)},
                {"systemValue", parameter.SystemValueType}, {"componentType", parameter.ComponentType},
                {"mask", parameter.Mask}, {"readWriteMask", parameter.ReadWriteMask},
            });
        }
        return S_OK;
    };
    if (FAILED(signature(shader.InputParameters, &ID3D12ShaderReflection::GetInputParameterDesc, result["inputs"])) ||
        FAILED(signature(shader.OutputParameters, &ID3D12ShaderReflection::GetOutputParameterDesc, result["outputs"]))) {
        return mcdr::err(operation, "DXIL signature reflection failed");
    }
    for (UINT index = 0; index < shader.BoundResources; ++index) {
        D3D12_SHADER_INPUT_BIND_DESC resource{};
        if (FAILED(reflection->GetResourceBindingDesc(index, &resource)) || !resource.Name) {
            return mcdr::err(operation, "DXIL binding reflection failed");
        }
        result["resources"].push_back(Json{
            {"name", resource.Name}, {"kind", resource.Type}, {"register", resource.BindPoint},
            {"space", resource.Space}, {"count", resource.BindCount == UINT_MAX ? 0u : resource.BindCount},
            {"dimension", resource.Dimension}, {"returnType", resource.ReturnType},
            {"comparison", (resource.uFlags & D3D_SIF_COMPARISON_SAMPLER) != 0},
        });
        if (resource.Type != D3D_SIT_CBUFFER) continue;
        auto* bufferReflection = reflection->GetConstantBufferByName(resource.Name);
        D3D12_SHADER_BUFFER_DESC buffer{};
        if (!bufferReflection || FAILED(bufferReflection->GetDesc(&buffer)) || !buffer.Name) {
            return mcdr::err(operation, "DXIL constant-buffer reflection failed");
        }
        Json members = Json::array();
        for (UINT variableIndex = 0; variableIndex < buffer.Variables; ++variableIndex) {
            auto* variable = bufferReflection->GetVariableByIndex(variableIndex);
            D3D12_SHADER_VARIABLE_DESC member{};
            D3D12_SHADER_TYPE_DESC type{};
            if (!variable || FAILED(variable->GetDesc(&member)) || !member.Name ||
                !variable->GetType() || FAILED(variable->GetType()->GetDesc(&type))) {
                return mcdr::err(operation, "DXIL constant-member reflection failed");
            }
            members.push_back(Json{
                {"name", member.Name}, {"offset", member.StartOffset}, {"size", member.Size},
                {"rows", type.Rows}, {"columns", type.Columns}, {"elements", type.Elements},
                {"type", type.Type}, {"typeClass", type.Class}, {"matrixRows", type.Class == D3D_SVC_MATRIX_ROWS},
                {"used", (member.uFlags & D3D_SVF_USED) != 0},
            });
        }
        result["constantBuffers"].push_back(Json{
            {"name", buffer.Name}, {"size", buffer.Size}, {"members", std::move(members)},
        });
    }
    return result.dump(-1, ' ', false, Json::error_handler_t::replace);
#endif
}

std::string backendWideToUtf8(const std::wstring& w) {
    if (w.empty()) {
        return std::string();
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0) {
        return std::string();
    }
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr,
                        nullptr);
    return out;
}

mcdr::Result<void> compileHlslResource(const wchar_t* shader, const std::string& entry,
                                      const std::string& profile, std::vector<uint8_t>& outDxil) {
    const auto source = loadHlslResource(shader);
    if (!source) return std::unexpected(source.error());
    return compileHlslToDxil(std::string(*source), entry, profile, outDxil);
}

mcdr::Result<void> compileBindlessHlslResource(const wchar_t* shader, const std::string& entry,
                                               const std::string& profile, std::vector<uint8_t>& outDxil) {
    const auto source = loadHlslResource(shader);
    if (!source) return std::unexpected(source.error());
    const auto prelude = loadHlslResource(L"ORDINARY_BINDLESS");
    if (!prelude) return std::unexpected(prelude.error());
    std::string merged;
    merged.reserve(prelude->size() + source->size() + 1);
    merged.append(*prelude);
    merged.push_back('\n');
    merged.append(*source);
    return compileHlslToDxil(merged, entry, profile, outDxil);
}

std::string formatBackendResult(HRESULT hr) {
    char buf[64];
    snprintf(buf, sizeof(buf), "HRESULT 0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

std::string graphicsShaderModelProfile() {
    if (!deviceContext().caps.dxcAvailable) return {};
    if (effectiveShaderModel(deviceContext().caps) < D3D_SHADER_MODEL_6_9) return {};
    return "6_9";
}

mcdr::Result<std::string> bindlessGraphicsHlsl(std::string_view source, const PipelineDesc& pipeline) {
    struct Token { size_t begin, end; };
    std::vector<Token> tokens;
    const auto word = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '_';
    };
    for (size_t pos = 0; pos < source.size();) {
        const auto begin = pos++;
        const auto ch = source[begin];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        if (source.substr(begin, 2) == "//") {
            pos = source.find('\n', pos);
            if (pos == source.npos) break;
            continue;
        }
        if (source.substr(begin, 2) == "/*") {
            pos = source.find("*/", pos + 1);
            if (pos == source.npos) return mcdr::err("graphicsShader", "Unterminated HLSL comment");
            pos += 2;
            continue;
        }
        if (ch == '"') {
            while (pos < source.size()) {
                if (source[pos++] == '"') break;
                if (source[pos - 1] == '\\' && pos < source.size()) ++pos;
            }
        } else if (word(ch)) {
            while (pos < source.size() && word(source[pos])) ++pos;
        }
        tokens.push_back({begin, pos});
    }
    const auto token = [&](size_t pos) {
        return source.substr(tokens[pos].begin, tokens[pos].end - tokens[pos].begin);
    };
    const auto prelude = loadHlslResource(L"ORDINARY_BINDLESS");
    if (!prelude) return std::unexpected(prelude.error());
    std::string output(*prelude);
    size_t copied = 0;
    for (size_t pos = 2; pos + 3 < tokens.size(); ++pos) {
        if (token(pos) != "register" || token(pos - 1) != ":" || token(pos + 1) != "(") continue;
        const auto reg = token(pos + 2);
        size_t close = pos + 3;
        if (token(close) == ",") {
            if (close + 2 >= tokens.size() || token(close + 1) != "space0") continue;
            close += 2;
        }
        if (token(close) != ")" || reg.size() < 2) continue;
        const char kind = reg.front();
        if (kind != 'b' && kind != 's' && kind != 't') continue;
        unsigned number = 0;
        const auto parsed = std::from_chars(reg.data() + 1, reg.data() + reg.size(), number);
        if (parsed.ec != std::errc{} || parsed.ptr != reg.data() + reg.size())
            return mcdr::err("graphicsShader", "Invalid resource register");
        unsigned index = 0;
        bool matched = false;
        for (const auto& binding : pipeline.bindings) {
            if ((binding.type == 0) != (kind == 'b')) continue;
            if (binding.reg == number && (kind != 's' || binding.type == 1)) {
                matched = true;
                break;
            }
            ++index;
        }
        if (!matched) return mcdr::err("graphicsShader", "Undeclared resource register " + std::string(reg));
        if (kind == 'b') {
            output.append(source.substr(copied, tokens[pos + 2].begin - copied));
            output += "b" + std::to_string(index);
            copied = tokens[pos + 2].end;
            continue;
        }
        if (pos < 3 || close + 1 >= tokens.size() || token(close + 1) != ";")
            return mcdr::err("graphicsShader", "Unsupported resource declaration");
        const size_t name = pos - 2;
        size_t type = name - 1;
        if (token(type) == ">") {
            unsigned depth = 1;
            while (type > 0 && depth != 0) {
                --type;
                if (token(type) == "<") --depth;
                else if (token(type) == ">") ++depth;
            }
            if (type == 0 || depth != 0) return mcdr::err("graphicsShader", "Invalid resource type");
            --type;
        }
        if (!word(token(type).front()) || !word(token(name).front()) || index >= 64)
            return mcdr::err("graphicsShader", "Invalid resource binding or array");
        output.append(source.substr(copied, tokens[type].begin - copied));
        output += kind == 's' ? "MCDR_DRAW_SAMPLER(" : "MCDR_DRAW_SRV(";
        output.append(token(name));
        if (kind == 't' || kind == 's') {
            output += ", " + std::to_string(index / 4) + ", " + std::to_string(index % 4);
        }
        output += ", ";
        output.append(source.substr(tokens[type].begin, tokens[type].end - tokens[type].begin));
        output += ")";
        copied = tokens[close + 1].end;
        pos = close + 1;
    }
    output.append(source.substr(copied));
    return output;
}

std::string sm69RequirementText() {
    if (!deviceContext().caps.dxcAvailable) {
        return "Shader model 6.9 requires the DXC runtime beside MCDR.dll: " + deviceContext().caps.dxcNote;
    }
    return "shader model 6.9 is required and there is no SM 5.1 fallback any more, but the device "
           "reports SM " + std::string(shaderModelName(deviceContext().caps.shaderModel)) +
           " (Agility SDK 619's D3D12Core.dll must sit next to MCDR.dll and be opted in)";
}

std::string firstLine(const std::string& text) {
    const size_t nl = text.find_first_of("\r\n");
    std::string line = nl == std::string::npos ? text : text.substr(0, nl);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
    }
    if (line.size() > 220) {
        line.resize(220);
        line += "...";
    }
    return line;
}

std::string errorMessage(const mcdr::Error& e) { return e.message; }

}
