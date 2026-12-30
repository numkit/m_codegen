// src/jit_cache.cpp — JIT cache key computation, disk cache validation, and async/sync compilation.

#include "jit_internal.hpp"

#include <numkit/codegen/aot.hpp>
#include <numkit/codegen/aot_config.hpp>
#include <numkit/m_codegen/driver.hpp>
#include <numkit/m_codegen/ir.hpp>
#include <numkit/m_codegen/keel_emitter.hpp>
#include <numkit/m_codegen/project_graph.hpp>
#include <numkit/sys/env.hpp>
#include <numkit/sys/plugin.hpp>

#include <keel/algo.h>
#include <keel/atomic.h>
#include <keel/crypto/digest.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash.h>
#include <keel/time.h>

namespace numkit::m_codegen::jit {

namespace {

bool isSupportedConcreteDtype(ValueType vt) noexcept
{
    switch (vt) {
    case ValueType::DOUBLE:
    case ValueType::SINGLE:
    case ValueType::COMPLEX:
    case ValueType::COMPLEX_SINGLE:
    case ValueType::LOGICAL:
    case ValueType::CHAR:
    case ValueType::INT8:
    case ValueType::INT16:
    case ValueType::INT32:
    case ValueType::INT64:
    case ValueType::UINT8:
    case ValueType::UINT16:
    case ValueType::UINT32:
    case ValueType::UINT64:
        return true;
    default:
        return false;
    }
}

keel::String formatHexSha256(const keel::StaticArray<keel::u8, 32u> &digest)
{
    static constexpr char kHex[] = "0123456789abcdef";
    keel::String out = keel::String::with_capacity(64u);
    for (keel::usize i = 0u; i < 32u; ++i) {
        const keel::u8 b = digest[i];
        out.push_back(kHex[(b >> 4u) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

keel::u64 nextTempSequence() noexcept
{
    static keel::Atomic<keel::u64> seq{1u};
    return seq.fetch_add(1u, keel::MemoryOrder::Relaxed);
}

struct CachedArtifactFile {
    keel::String path;
    keel::u64    sizeBytes = 0u;
    keel::i64    mtimeNs   = 0;

    CachedArtifactFile() noexcept = default;
    CachedArtifactFile(keel::String p, keel::u64 sz, keel::i64 mt) noexcept
        : path(keel::move(p)), sizeBytes(sz), mtimeNs(mt)
    {}
    CachedArtifactFile(CachedArtifactFile &&) noexcept = default;
    CachedArtifactFile &operator=(CachedArtifactFile &&) noexcept = default;
};

} // namespace

bool isSupportedDenseConcreteValue(const Value &v) noexcept
{
    return !v.isSparse() && !v.isUnset() && !v.isDeleted()
           && isSupportedConcreteDtype(v.type());
}

keel::String resolveDefaultCacheDir(keel::StringRef explicitDir)
{
    if (!explicitDir.empty()) return keel::String::from(explicitDir);
    keel::String envDir = sys::envGet("NUMKIT_JIT_CACHE_DIR");
    if (!envDir.empty()) return envDir;
    auto osCache = keel::fs_cache_dir();
    if (osCache.is_ok() && !osCache->empty())
        return keel::path_join(osCache->as_ref(), "numkit", "jit");
    auto tmp = keel::fs_temp_dir();
    return keel::path_join(tmp.is_ok() ? tmp->as_ref() : keel::StringRef("/tmp"),
                           "numkit_jit_cache");
}

keel::StringRef extractLeafFunctionName(keel::StringRef qualifiedName) noexcept
{
    const keel::usize gt = qualifiedName.rfind('>');
    if (gt != keel::kInvalidIndex && gt + 1u < qualifiedName.size())
        return qualifiedName.substr(gt + 1u);
    const keel::usize dot = qualifiedName.rfind('.');
    if (dot != keel::kInvalidIndex && dot + 1u < qualifiedName.size())
        return qualifiedName.substr(dot + 1u);
    return qualifiedName;
}

keel::u64 mixAotModulesFp(keel::u64 baseFp, keel::ArrayRef<sys::AotModuleDef> mods) noexcept
{
    keel::u64 h = baseFp ^ 0x9E3779B97F4A7C15ULL;
    for (const auto &m : mods) {
        h ^= keel::fnv1a64_chars(m.name.data(), m.name.size());
        h *= 0x100000001B3ULL;
        const keel::u64 meta = (keel::as<keel::u64>(m.funcs.size()) << 2u)
                             | (m.isPlugin ? 2ULL : 0ULL)
                             | (m.isIsolated ? 1ULL : 0ULL);
        h ^= meta;
        h *= 0x100000001B3ULL;
    }
    return h;
}

keel::usize writeHexU64Buf(char *dst, keel::u64 val) noexcept
{
    static constexpr char kHex[] = "0123456789abcdef";
    for (keel::usize i = 0u; i < 16u; ++i)
        dst[i] = kHex[(val >> (60u - i * 4u)) & 0x0Fu];
    return 16u;
}

keel::usize writeArgSigBuf(char *dst, const Value &v) noexcept
{
    if (!isSupportedDenseConcreteValue(v)) { dst[0] = 'D'; return 1u; }
    static constexpr char kHex[] = "0123456789abcdef";
    const keel::u8 code = keel::as<keel::u8>(v.type());
    dst[0] = kHex[(code >> 4u) & 0x0Fu];
    dst[1] = kHex[code & 0x0Fu];
    const Dims &d = v.dims();
    if (d.isScalar()) { dst[2] = 's'; return 3u; }
    const keel::i32 nd = d.ndim();
    if (nd <= 2) {
        const keel::usize r = d.rows(), c = d.cols();
        dst[2] = (r == 0u && c == 0u) ? 'z' : ((r == 1u && c > 1u) ? 'r' : ((c == 1u && r > 1u) ? 'c' : 'm'));
        return 3u;
    }
    dst[2] = 'n';
    char rev[24];
    keel::usize rem = keel::as<keel::usize>(nd), n = 0u;
    do { rev[n++] = keel::as<char>('0' + (rem % 10u)); rem /= 10u; } while (rem != 0u);
    for (keel::usize i = 0u; i < n; ++i) dst[3u + i] = rev[n - 1u - i];
    return 3u + n;
}

keel::String buildSlowSlotKey(keel::u64 srcFp, keel::StringRef funcName, keel::ArrayRef<Value> args)
{
    keel::String key;
    char buf[32];
    key.append(keel::StringRef(buf, writeHexU64Buf(buf, srcFp)));
    key.push_back('|');
    key.append(funcName);
    key.push_back('|');
    for (keel::usize i = 0u; i < args.size(); ++i) {
        if (i > 0u) key.push_back(',');
        key.append(keel::StringRef(buf, writeArgSigBuf(buf, args[i])));
    }
    return key;
}

bool isCachedArtifactName(keel::StringRef name, keel::StringRef ext) noexcept
{
    return name.size() > ext.size()
           && name.substr(name.size() - ext.size()) == ext
           && name.find(".tmp.") == keel::kInvalidIndex;
}

bool invokeJitFn(JitCallFn fn, Engine &eng, keel::ArrayRef<Value> args,
                 keel::usize nargout, keel::MutArrayRef<Value> outs)
{
    const keel::usize cap = outs.size() > 0u ? outs.size() : (nargout > 0u ? nargout : 1u);
    keel::SmallArray<Value, 4> tmp;
    tmp.resize(cap);
    if (!fn(args.data(), args.size(), nargout, tmp.data(), eng.allocator()))
        return false;
    const keel::usize copyN = nargout < outs.size() ? nargout : outs.size();
    for (keel::usize i = 0u; i < copyN; ++i)
        outs[i] = keel::move(tmp[i]);
    return true;
}

JitSessionImpl::JitSessionImpl(JitOptions o)
    : opts(keel::move(o)),
      resolvedCacheDir(resolveDefaultCacheDir(opts.cacheDir)),
      aotAvailable(numkit::codegen::aot::available())
{
    if (opts.enableDiskCache && !resolvedCacheDir.empty())
        keel::discard(keel::fs_create_dirs(resolvedCacheDir));
}

JitSessionImpl::~JitSessionImpl() noexcept
{
    {
        keel::LockGuard<keel::Mutex> lock(mtx);
        asyncStopping = true;
        asyncQueue.clear();
    }
    asyncCv.notify_all();
    if (asyncThreadStarted && asyncThread.joinable()) {
        asyncThread.join();
        asyncThreadStarted = false;
    }
}

void JitSessionImpl::runAsyncCompileWorker() noexcept
{
    for (;;) {
        AsyncCompileJob job;
        {
            keel::UniqueLock<keel::Mutex> lock(mtx);
            asyncCv.wait(lock, [this]() {
                return asyncStopping || !asyncQueue.empty();
            });
            if (asyncStopping) {
                break;
            }
            job = keel::move(asyncQueue[0u]);
            asyncQueue.erase(0u);
        }

        JitCallFn compiledFn = nullptr;
        bool okCompile = false;
        try {
            keel::discard(compileOrLoad(
                job.sourceText.as_ref(),
                job.entryName.as_ref(),
                job.paramTypes.as_ref(),
                &compiledFn,
                job.aotModules.as_ref()
            ));
            okCompile = (compiledFn != nullptr);
        } catch (...) {
            okCompile = false;
        }

        {
            keel::LockGuard<keel::Mutex> lock(mtx);
            DispatchSlot *slot = dispatchSlots.get(job.slotKey.as_ref());
            if (slot) {
                slot->compileQueued = false;
                if (okCompile) {
                    slot->nativeFn = compiledFn;
                } else {
                    slot->uncompilable = true;
                }
            }
            if (!okCompile) {
                ++stats.compileFailures;
            }
        }
    }
}

bool JitSessionImpl::openValidatedJitLib(keel::StringRef libPath, keel::DynLib &outLib,
                                         JitCallFn &outFn, keel::String &outErr)
{
    auto libRes = keel::DynLib::open(libPath);
    if (libRes.is_err()) {
        outErr = keel::String::from(keel::error_message(libRes.error()));
        return false;
    }
    keel::DynLib lib = keel::move(*libRes);
    auto abiFn = lib.symbol<NumkitPluginAbiVersionFn>("numkit_plugin_abi_version");
    if (!abiFn || abiFn() != NUMKIT_PLUGIN_ABI_VERSION) {
        outErr = keel::String::from("incompatible plugin ABI version");
        return false;
    }
    outFn = lib.symbol<JitCallFn>("numkit_jit_call");
    if (!outFn) {
        outErr = keel::String::from("missing numkit_jit_call symbol");
        return false;
    }
    keel::discard(keel::fs_set_mtime_now(libPath));
    outLib = keel::move(lib);
    return true;
}

bool JitSessionImpl::validateLibraryOnDisk(keel::StringRef libPath, keel::String &outErr)
{
    keel::DynLib lib;
    JitCallFn fn = nullptr;
    return openValidatedJitLib(libPath, lib, fn, outErr);
}

bool JitSessionImpl::loadModuleFromDiskLocked(keel::StringRef cacheKey, keel::StringRef libPath,
                                              LoadedModule &outMod, keel::String &outErr)
{
    if (const LoadedModule *already = modulesByKey.get(cacheKey)) {
        outMod = *already;
        return true;
    }
    keel::DynLib lib;
    JitCallFn fn = nullptr;
    if (!openValidatedJitLib(libPath, lib, fn, outErr)) return false;
    keel::discard(lib.release());
    outMod.cacheKey    = keel::String::from(cacheKey);
    outMod.libraryPath = keel::String::from(libPath);
    outMod.fn          = fn;
    modulesByKey.put(keel::String::from(cacheKey), outMod);
    return true;
}

void JitSessionImpl::pruneDiskCache(keel::StringRef protectedPath)
{
    if (!opts.enableDiskCache || resolvedCacheDir.empty()) return;
    if (opts.maxDiskCacheBytes == 0u && opts.maxDiskCacheFiles == 0u) return;
    if (!keel::fs_is_dir(resolvedCacheDir)) return;

    const keel::StringRef ext = sharedLibExt();
    keel::Array<CachedArtifactFile> files;
    keel::u64 totalBytes = 0u;
    keel::discard(keel::fs_read_dir(resolvedCacheDir, [&](const keel::DirEntry &de) -> bool {
        if (!de.is_file || !isCachedArtifactName(de.name, ext)) return true;
        auto st = keel::fs_stat(de.full_path);
        if (st.is_ok()) {
            totalBytes += st->size;
            files.push_back(CachedArtifactFile(keel::String::from(de.full_path),
                                               st->size, st->mtime_ns));
        }
        return true;
    }));
    if ((opts.maxDiskCacheFiles == 0u || files.size() <= opts.maxDiskCacheFiles)
        && (opts.maxDiskCacheBytes == 0u || totalBytes <= keel::as<keel::u64>(opts.maxDiskCacheBytes)))
        return;

    keel::sort(files.begin(), files.end(),
               [](const CachedArtifactFile &a, const CachedArtifactFile &b) noexcept {
                   return a.mtimeNs < b.mtimeNs;
               });
    keel::usize remaining = files.size();
    for (const auto &f : files) {
        const bool overF = opts.maxDiskCacheFiles > 0u && remaining > opts.maxDiskCacheFiles;
        const bool overB = opts.maxDiskCacheBytes > 0u && totalBytes > keel::as<keel::u64>(opts.maxDiskCacheBytes);
        if (!overF && !overB) break;
        if (!protectedPath.empty() && f.path.as_ref() == protectedPath && remaining > 1u) continue;
        if (keel::fs_remove(f.path).is_ok()) {
            totalBytes = totalBytes >= f.sizeBytes ? totalBytes - f.sizeBytes : 0u;
            --remaining;
        }
    }
}

CompiledSpecialization JitSessionImpl::compileOrLoad(keel::StringRef mSource,
                                                     keel::StringRef entryName,
                                                     keel::ArrayRef<InferredType> paramTypes,
                                                     JitCallFn *outFn,
                                                     keel::ArrayRef<sys::AotModuleDef> aotModules)
{
    if (!numkit::codegen::aot::available())
        throw keel::Exception("numkit jit: no external C++ compiler available");

    const keel::String key = computeCacheKey(
        mSource, entryName, paramTypes, opts.enableBridge, aotModules,
        opts.sdkProfile.engineInitStmts.as_ref());
    const keel::String finalLibPath = keel::path_join(
        resolvedCacheDir, keel::format("{}{}", key, sharedLibExt()));

    {
        keel::LockGuard<keel::Mutex> lock(mtx);
        if (const LoadedModule *existing = modulesByKey.get(key)) {
            if (outFn) *outFn = existing->fn;
            ++stats.cacheHits;
            return CompiledSpecialization(key.clone(), existing->libraryPath.clone(), true);
        }
        if (!resolvedCacheDir.empty())
            keel::discard(keel::fs_create_dirs(resolvedCacheDir));
        if (opts.enableDiskCache && keel::fs_is_file(finalLibPath)) {
            keel::String err;
            if (outFn != nullptr) {
                LoadedModule mod;
                if (loadModuleFromDiskLocked(key, finalLibPath, mod, err)) {
                    *outFn = mod.fn;
                    ++stats.cacheHits;
                    return CompiledSpecialization(key.clone(), finalLibPath.clone(), true);
                }
            } else if (validateLibraryOnDisk(finalLibPath, err)) {
                ++stats.cacheHits;
                return CompiledSpecialization(key.clone(), finalLibPath.clone(), true);
            }
            keel::discard(keel::fs_remove(finalLibPath));
        }
    }

    ProjectOptions popts;
    popts.entryName = keel::String::from(entryName);
    popts.aotModules.reserve(aotModules.size());
    for (keel::usize i = 0u; i < aotModules.size(); ++i)
        popts.aotModules.push_back(aotModules[i].clone());
    ProjectGraph pg = buildProjectGraphFromSource(mSource, "<jit>", popts);
    IrModule irMod  = lowerProjectToIr(pg, paramTypes, numkit::codegen::LowerMode::JitKernel);
    if (irMod.requiresSdk && !opts.enableBridge)
        throw keel::Exception("numkit jit: dynamic construct declined");

    KeelEmitOptions eopts;
    eopts.mode       = numkit::codegen::LowerMode::JitKernel;
    eopts.exportName = keel::format("__numkit_jit_{}", key.substr(0u, 16u));
    eopts.sdkProfile = opts.sdkProfile.clone();
    KeelEmitResult em = emitKeelCpp(irMod, eopts);

    const keel::String tmpLibPath = keel::path_join(
        resolvedCacheDir,
        keel::format("{}.tmp.{}.{}{}", key, keel::monotonic_ns(), nextTempSequence(), sharedLibExt()));
    numkit::codegen::aot::CompileOptions copts =
        irMod.requiresSdk
            ? driver::defaultMSdkCompileOptions(opts.sdkProfile, /*forPlugin=*/true)
            : numkit::codegen::aot::defaultPluginCompileOptions();
    numkit::codegen::aot::appendExtraAotDeps(copts, em.extraIncludeDirs.as_ref(),
                                             em.extraLinkLibs.as_ref());
    const numkit::codegen::aot::CompileResult cr = numkit::codegen::aot::compileToSharedLibrary(
        em.cppSource, tmpLibPath, copts);
    keel::discard(keel::fs_remove(keel::format("{}.cpp", tmpLibPath)));
    keel::discard(keel::fs_remove(keel::format("{}.obj", tmpLibPath)));
    keel::discard(keel::fs_remove(keel::format("{}.build.bat", tmpLibPath)));
    if (!cr.ok()) {
        keel::discard(keel::fs_remove(tmpLibPath));
        throw keel::Exception(
            keel::format("numkit jit: C++ compilation failed for '{}': {}", entryName, cr.log).c_str());
    }

    keel::String loadTarget = tmpLibPath.clone();
    if (opts.enableDiskCache
        && (keel::fs_rename(tmpLibPath, finalLibPath).is_ok() || keel::fs_is_file(finalLibPath))) {
        keel::discard(keel::fs_remove(tmpLibPath));
        loadTarget = finalLibPath.clone();
    }

    keel::LockGuard<keel::Mutex> lock(mtx);
    keel::String loadErr;
    if (outFn != nullptr) {
        LoadedModule mod;
        if (!loadModuleFromDiskLocked(key, loadTarget, mod, loadErr)) {
            if (!opts.enableDiskCache) keel::discard(keel::fs_remove(loadTarget));
            throw keel::Exception(
                keel::format("numkit jit: failed loading '{}': {}", loadTarget, loadErr).c_str());
        }
        *outFn = mod.fn;
    } else if (!validateLibraryOnDisk(loadTarget, loadErr)) {
        if (!opts.enableDiskCache) keel::discard(keel::fs_remove(loadTarget));
        throw keel::Exception(
            keel::format("numkit jit: failed validating '{}': {}", loadTarget, loadErr).c_str());
    }
    ++stats.cacheMisses;
    pruneDiskCache(loadTarget);
    return CompiledSpecialization(key.clone(), loadTarget.clone(), false);
}

InferredType inferArgType(const Value &v)
{
    if (!isSupportedDenseConcreteValue(v)) return InferredType::dynamic();
    const ValueType vt = v.type();
    const Dims &d = v.dims();
    if (d.isScalar()) return InferredType::scalar(vt);
    if (d.ndim() <= 2) {
        const keel::usize r = d.rows(), c = d.cols();
        if (r == 0u && c == 0u) return InferredType::concrete(vt, Shape::dims(0u, 0u));
        if (r == 1u && c > 1u) return InferredType::concrete(vt, Shape::rowVector());
        if (c == 1u && r > 1u) return InferredType::concrete(vt, Shape::colVector());
        return InferredType::concrete(vt, Shape::ndShape({0u, 0u}));
    }
    return InferredType::concrete(vt, Shape::ndShape(keel::Array<keel::usize>(keel::as<keel::usize>(d.ndim()), keel::usize{0u})));
}

keel::String computeCacheKey(keel::StringRef mSource, keel::StringRef entryName,
                             keel::ArrayRef<InferredType> paramTypes,
                             bool enableBridge,
                             keel::ArrayRef<sys::AotModuleDef> aotModules,
                             keel::ArrayRef<keel::String> sdkInitStmts)
{
    keel::crypto::Sha256 sha;
    sha.update(keel::StringRef("numkit-jit-cache-keel-v14|"));
    const keel::String cxxEnv = sys::envGet("NUMKIT_CXX");
    const keel::StringRef cxxId = cxxEnv.empty() ? keel::StringRef(NUMKIT_CODEGEN_AOT_CXX) : cxxEnv.as_ref();
    const keel::String header = keel::format(
        "abi={}|cxx={}|portable={}|bridge={}|entry={}|params=",
        keel::u32{NUMKIT_PLUGIN_ABI_VERSION}, cxxId, sys::envGet("NUMKIT_AOT_PORTABLE"),
        enableBridge ? 1 : 0, entryName);
    sha.update(header.as_ref());
    if (!sdkInitStmts.empty()) {
        sha.update(keel::StringRef("|sdk="));
        for (const auto &st : sdkInitStmts) { sha.update(st.as_ref()); sha.update(keel::StringRef(";")); }
    }
    for (keel::usize i = 0u; i < paramTypes.size(); ++i) {
        if (i > 0u) sha.update(keel::StringRef(","));
        const keel::String ts = paramTypes[i].str();
        sha.update(ts.as_ref());
    }
    if (!aotModules.empty()) {
        sha.update(keel::StringRef("|aot="));
        for (keel::usize i = 0u; i < aotModules.size(); ++i) {
            const auto &m = aotModules[i];
            const keel::String sig = keel::format("{}:{}:{}:{};", m.name, m.isPlugin ? 1 : 0,
                                                  m.isIsolated ? 1 : 0, m.funcs.size());
            sha.update(sig.as_ref());
        }
    }
    sha.update(keel::StringRef("|src="));
    sha.update(mSource);
    return formatHexSha256(sha.finalize());
}

} // namespace numkit::m_codegen::jit
