module;

#include "_d3d12_module_prelude.h"
#include <charconv>
#include <memory>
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
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    std::wstring directory;
    std::string path;
    std::string note;
    std::string versionTag;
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
        for (const auto& path : {compilerPath, validatorPath}) {
            WIN32_FILE_ATTRIBUTE_DATA attributes{};
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
                result->versionTag.clear();
                break;
            }
            result->versionTag += std::to_string(attributes.nFileSizeHigh) + ":" +
                std::to_string(attributes.nFileSizeLow) + ":" +
                std::to_string(attributes.ftLastWriteTime.dwHighDateTime) + ":" +
                std::to_string(attributes.ftLastWriteTime.dwLowDateTime) + ":";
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

std::wstring dxilCachePath(const std::wstring& dir, uint64_t key) {
    return dir + L"\\" + std::to_wstring(key) + L".dxil";
}

bool dxilCacheLoad(const std::wstring& dir, uint64_t key, std::vector<uint8_t>& out) {
    if (dir.empty()) return false;
    const HANDLE f = CreateFileW(dxilCachePath(dir, key).c_str(), GENERIC_READ, FILE_SHARE_READ,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size) || size.QuadPart <= 0 || size.QuadPart > (64 << 20)) {
        CloseHandle(f);
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &read, nullptr);
    CloseHandle(f);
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
    if (!validContainer) {
        out.clear();
        return false;
    }
    return true;
}

void dxilCacheStore(const std::wstring& dir, uint64_t key, const std::vector<uint8_t>& dxil) {
    if (dir.empty() || dxil.empty()) return;
    CreateDirectoryW(dir.c_str(), nullptr);
    static std::atomic<uint64_t> serial{0};
    const std::wstring target = dxilCachePath(dir, key);
    const std::wstring temporary = target + L"." + std::to_wstring(GetCurrentProcessId()) +
                                   L"." + std::to_wstring(serial.fetch_add(1)) + L".tmp";
    const HANDLE f = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                                 CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const bool complete = WriteFile(f, dxil.data(), static_cast<DWORD>(dxil.size()), &written, nullptr)
                          && written == dxil.size();
    CloseHandle(f);
    if (!complete || !MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temporary.c_str());
    }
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
    const bool cacheEnabled = !runtime.versionTag.empty() && !(cacheEnv != nullptr && cacheEnv[0] == '0');
    const std::wstring cacheDir = cacheEnabled ? dxilCacheDirectory(runtime.directory) : std::wstring();
    uint64_t cacheKey = 0;
    if (cacheEnabled) {
        constexpr char contract[] = "mcdr-dxc-cache-v3";
        cacheKey = fnv1a64(contract, sizeof(contract));
        cacheKey = fnv1a64(runtime.versionTag.data(), runtime.versionTag.size(), cacheKey);
        const uint64_t profileLength = profile.size();
        cacheKey = fnv1a64(&profileLength, sizeof(profileLength), cacheKey);
        cacheKey = fnv1a64(profile.data(), profile.size(), cacheKey);
        const uint64_t entryLength = entryName.size();
        cacheKey = fnv1a64(&entryLength, sizeof(entryLength), cacheKey);
        cacheKey = fnv1a64(entryName.data(), entryName.size(), cacheKey);
        cacheKey = fnv1a64(source.data(), source.size(), cacheKey);
        if (dxilCacheLoad(cacheDir, cacheKey, outDxil)) {
            dbgLogInfo("compileHlslToDxil: %s entry=%s -> %zu bytes DXIL (disk cache hit)",
                       profile.c_str(), entryName.c_str(), outDxil.size());
            return {};
        }
    }
    const double p98CompileT0 = nowMs();
    {
        auto compiled = compileWithDxc(runtime.utils.Get(), runtime.compiler.Get(), source.data(),
                                       source.size(), entryName, profile, outDxil);
        if (!compiled) return std::unexpected<mcdr::Error>(std::move(compiled.error()));
    }
    dbgLogInfo("compileHlslToDxil: %s entry=%s -> %zu bytes DXIL (took %.0f ms)", profile.c_str(),
               entryName.c_str(), outDxil.size(), nowMs() - p98CompileT0);
    if (cacheEnabled) {
        dxilCacheStore(cacheDir, cacheKey, outDxil);
    }
    return {};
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
        if (kind == 't') {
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
