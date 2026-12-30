#pragma once
// src/jit_internal.hpp — Internal shared state and helpers for Tiered Native JIT.

#include <numkit/m_codegen/jit.hpp>

#include <keel/array.h>
#include <keel/dynlib.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <keel/thread.h>

namespace numkit::m_codegen::jit {

using JitCallFn = bool (*)(const numkit::Value *, keel::usize, keel::usize,
                           numkit::Value *, keel::Allocator *);

constexpr keel::StringRef sharedLibExt() noexcept
{
#if defined(_WIN32)
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";
#endif
}

[[nodiscard]] bool isSupportedDenseConcreteValue(const Value &v) noexcept;
[[nodiscard]] keel::String resolveDefaultCacheDir(keel::StringRef explicitDir);
[[nodiscard]] keel::StringRef extractLeafFunctionName(keel::StringRef qualifiedName) noexcept;
[[nodiscard]] keel::u64 mixAotModulesFp(keel::u64 baseFp, keel::ArrayRef<sys::AotModuleDef> mods) noexcept;
[[nodiscard]] keel::usize writeHexU64Buf(char *dst, keel::u64 val) noexcept;
[[nodiscard]] keel::usize writeArgSigBuf(char *dst, const Value &v) noexcept;
[[nodiscard]] keel::String buildSlowSlotKey(keel::u64 srcFp, keel::StringRef funcName, keel::ArrayRef<Value> args);
[[nodiscard]] bool isCachedArtifactName(keel::StringRef name, keel::StringRef ext) noexcept;
[[nodiscard]] bool invokeJitFn(JitCallFn fn, Engine &eng, keel::ArrayRef<Value> args,
                               keel::usize nargout, keel::MutArrayRef<Value> outs);

struct LoadedModule {
    keel::String cacheKey;
    keel::String libraryPath;
    JitCallFn    fn = nullptr;

    LoadedModule() noexcept = default;
    LoadedModule(const LoadedModule &o)
        : cacheKey(o.cacheKey.clone()), libraryPath(o.libraryPath.clone()), fn(o.fn)
    {}
    LoadedModule &operator=(const LoadedModule &o)
    {
        if (this != &o) {
            cacheKey    = o.cacheKey.clone();
            libraryPath = o.libraryPath.clone();
            fn          = o.fn;
        }
        return *this;
    }
    LoadedModule(LoadedModule &&) noexcept = default;
    LoadedModule &operator=(LoadedModule &&) noexcept = default;
    ~LoadedModule() noexcept = default;
};

struct DispatchSlot {
    keel::usize  callCount     = 0u;
    bool         uncompilable  = false;
    bool         compileQueued = false;
    bool         diskChecked   = false;
    JitCallFn    nativeFn      = nullptr;
    keel::String cacheKey;
};

struct AsyncCompileJob {
    keel::String                   slotKey;
    keel::String                   sourceText;
    keel::String                   entryName;
    keel::Array<InferredType>      paramTypes;
    keel::Array<sys::AotModuleDef> aotModules;
};

struct JitSessionImpl {
    JitOptions                                opts;
    keel::String                              resolvedCacheDir;
    mutable keel::Mutex                       mtx;
    JitStats                                  stats;
    keel::HashMap<keel::String, LoadedModule> modulesByKey;
    keel::HashMap<keel::String, DispatchSlot> dispatchSlots;
    bool                                      aotAvailable = false;
    keel::CondVar                             asyncCv;
    keel::Array<AsyncCompileJob>              asyncQueue;
    keel::Thread                              asyncThread;
    bool                                      asyncThreadStarted = false;
    bool                                      asyncStopping = false;

    explicit JitSessionImpl(JitOptions o);
    ~JitSessionImpl() noexcept;

    void runAsyncCompileWorker() noexcept;
    static bool openValidatedJitLib(keel::StringRef libPath, keel::DynLib &outLib,
                                    JitCallFn &outFn, keel::String &outErr);
    bool validateLibraryOnDisk(keel::StringRef libPath, keel::String &outErr);
    bool loadModuleFromDiskLocked(keel::StringRef cacheKey, keel::StringRef libPath,
                                  LoadedModule &outMod, keel::String &outErr);
    void pruneDiskCache(keel::StringRef protectedPath);
    CompiledSpecialization compileOrLoad(keel::StringRef mSource,
                                         keel::StringRef entryName,
                                         keel::ArrayRef<InferredType> paramTypes,
                                         JitCallFn *outFn = nullptr,
                                         keel::ArrayRef<sys::AotModuleDef> aotModules = {});
};

} // namespace numkit::m_codegen::jit
