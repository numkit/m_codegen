// src/jit.cpp — JitSession lifecycle and Engine tiered dispatch hook.

#include "jit_internal.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash.h>

namespace numkit::m_codegen::jit {

JitSession::JitSession(JitOptions opts) : impl_(keel::make_arc<JitSessionImpl>(keel::move(opts))) {}
JitSession::~JitSession() = default;
JitSession::JitSession(JitSession &&) noexcept = default;
JitSession &JitSession::operator=(JitSession &&) noexcept = default;

const JitOptions &JitSession::options() const noexcept { return impl_->opts; }
const keel::String &JitSession::cacheDir() const noexcept { return impl_->resolvedCacheDir; }
JitStats JitSession::stats() const noexcept { keel::LockGuard<keel::Mutex> lock(impl_->mtx); return impl_->stats; }
void JitSession::resetStats() noexcept { keel::LockGuard<keel::Mutex> lock(impl_->mtx); impl_->stats = JitStats{}; }

keel::usize JitSession::clearDiskCache()
{
    keel::LockGuard<keel::Mutex> lock(impl_->mtx);
    keel::usize removed = 0u;
    if (impl_->resolvedCacheDir.empty() || !keel::fs_is_dir(impl_->resolvedCacheDir)) return 0u;
    const keel::StringRef ext = sharedLibExt();
    keel::Array<keel::String> toRemove;
    keel::discard(keel::fs_read_dir(impl_->resolvedCacheDir, [&](const keel::DirEntry &de) -> bool {
        if (de.is_file && isCachedArtifactName(de.name, ext))
            toRemove.push_back(keel::String::from(de.full_path));
        return true;
    }));
    for (const auto &p : toRemove) if (keel::fs_remove(p).is_ok()) ++removed;
    return removed;
}

CompiledSpecialization JitSession::compilePluginCached(keel::StringRef mSource,
                                                       keel::StringRef entryName,
                                                       keel::ArrayRef<InferredType> paramTypes)
{
    return impl_->compileOrLoad(mSource, entryName, paramTypes, nullptr);
}

CompiledSpecialization JitSession::registerCompiledFunction(
    Engine &engine, keel::StringRef mSource, keel::StringRef entryName,
    keel::ArrayRef<InferredType> paramTypes, keel::StringRef registerAs)
{
    JitCallFn fn = nullptr;
    CompiledSpecialization cs = impl_->compileOrLoad(mSource, entryName, paramTypes, &fn, engine.aotModules());
    const keel::StringRef regName = registerAs.empty() ? entryName : registerAs;
    keel::Arc<JitSessionImpl> keepAlive = impl_;
    engine.registerDynamicFunction(
        regName,
        [keepAlive, fn](keel::ArrayRef<Value> args, keel::usize nargout,
                        keel::MutArrayRef<Value> outs, CallContext &ctx) {
            {
                keel::LockGuard<keel::Mutex> lock(keepAlive->mtx);
                ++keepAlive->stats.nativeCalls;
            }
            if (!invokeJitFn(fn, coreEngine(ctx), args, nargout, outs))
                throw keel::Exception("numkit jit: native kernel invocation failed");
        });
    return cs;
}

void JitSession::attachToEngine(Engine &engine)
{
    keel::Arc<JitSessionImpl> state = impl_;
    engine.setTieredJitFastHook(
        [state](Engine &eng, keel::StringRef funcName, keel::StringRef sourceText,
                keel::u64 sourceFp, keel::ArrayRef<Value> args, keel::usize nargout,
                keel::MutArrayRef<Value> outs) -> bool {
            if (!state->aotAvailable) {
                keel::LockGuard<keel::Mutex> lock(state->mtx);
                ++state->stats.vmFallbackCalls;
                return false;
            }
            keel::usize maxNumel = 0u;
            for (const Value &a : args) {
                if (!state->opts.enableBridge && !isSupportedDenseConcreteValue(a)) {
                    keel::LockGuard<keel::Mutex> lock(state->mtx);
                    ++state->stats.vmFallbackCalls;
                    return false;
                }
                if (a.numel() > maxNumel) maxNumel = a.numel();
            }

            const keel::u64 rawFp = sourceFp != 0u ? sourceFp : keel::fnv1a64_chars(sourceText.data(), sourceText.size());
            const keel::u64 srcFp = mixAotModulesFp(rawFp, eng.aotModules());
            char keyBuf[256];
            keel::String heapKey;
            keel::StringRef slotKeyRef;
            if (18u + funcName.size() + args.size() * 24u <= sizeof(keyBuf)) {
                keel::usize pos = writeHexU64Buf(keyBuf, srcFp);
                keyBuf[pos++] = '|';
                for (keel::usize i = 0u; i < funcName.size(); ++i) keyBuf[pos++] = funcName[i];
                keyBuf[pos++] = '|';
                for (keel::usize i = 0u; i < args.size(); ++i) {
                    if (i > 0u) keyBuf[pos++] = ',';
                    pos += writeArgSigBuf(keyBuf + pos, args[i]);
                }
                slotKeyRef = keel::StringRef(keyBuf, pos);
            } else {
                heapKey = buildSlowSlotKey(srcFp, funcName, args);
                slotKeyRef = heapKey.as_ref();
            }

            JitCallFn fastFn = nullptr;
            bool shouldCompile = false;
            keel::StringRef entryName = extractLeafFunctionName(funcName);
            keel::SmallArray<InferredType, 8> paramTypes;
            {
                keel::LockGuard<keel::Mutex> lock(state->mtx);
                DispatchSlot *slot = state->dispatchSlots.get(slotKeyRef);
                if (slot && slot->nativeFn != nullptr) {
                    fastFn = slot->nativeFn;
                    ++state->stats.nativeCalls;
                } else if (slot && (slot->uncompilable || slot->compileQueued)) {
                    ++state->stats.vmFallbackCalls;
                    return false;
                } else {
                    if (!slot) {
                        slot = &state->dispatchSlots.try_insert(
                            keel::String::from(slotKeyRef), DispatchSlot{}).value[0];
                    }
                    ++slot->callCount;
                    paramTypes.reserve(args.size());
                    for (const Value &a : args) paramTypes.push_back(inferArgType(a));
                    if (slot->cacheKey.empty())
                        slot->cacheKey = computeCacheKey(sourceText, entryName, paramTypes.as_ref(),
                                                         state->opts.enableBridge, eng.aotModules());
                    if (const LoadedModule *inMem = state->modulesByKey.get(slot->cacheKey)) {
                        slot->nativeFn = inMem->fn;
                        fastFn = inMem->fn;
                        ++state->stats.cacheHits;
                        ++state->stats.nativeCalls;
                    } else if (!slot->diskChecked && state->opts.enableDiskCache && !state->resolvedCacheDir.empty()) {
                        slot->diskChecked = true;
                        const keel::String diskLib = keel::path_join(
                            state->resolvedCacheDir, keel::format("{}{}", slot->cacheKey, sharedLibExt()));
                        if (keel::fs_is_file(diskLib)) {
                            LoadedModule mod;
                            keel::String err;
                            if (state->loadModuleFromDiskLocked(slot->cacheKey, diskLib, mod, err)) {
                                slot->nativeFn = mod.fn;
                                fastFn = mod.fn;
                                ++state->stats.cacheHits;
                                ++state->stats.nativeCalls;
                            } else {
                                keel::discard(keel::fs_remove(diskLib));
                            }
                        }
                    }
                    if (!fastFn) {
                        const bool eager = state->opts.largeArrayElemThreshold > 0u
                                           && maxNumel >= state->opts.largeArrayElemThreshold;
                        if (!eager && slot->callCount < state->opts.hotThreshold) {
                            ++state->stats.vmFallbackCalls;
                            return false;
                        }
                        if (state->opts.asyncCompile && !state->asyncStopping) {
                            if (!state->asyncThreadStarted) {
                                auto th = keel::Thread::spawn(
                                    [raw = state.get()]() { raw->runAsyncCompileWorker(); },
                                    "numkit-jit-bg"
                                );
                                if (th.is_ok()) {
                                    state->asyncThread = keel::move(th.value());
                                    state->asyncThreadStarted = true;
                                }
                            }
                            if (state->asyncThreadStarted) {
                                slot->compileQueued = true;
                                AsyncCompileJob job;
                                job.slotKey = keel::String::from(slotKeyRef);
                                job.sourceText = keel::String::from(sourceText);
                                job.entryName = keel::String::from(entryName);
                                job.paramTypes.reserve(paramTypes.size());
                                for (keel::usize i = 0u; i < paramTypes.size(); ++i) {
                                    job.paramTypes.push_back(paramTypes[i]);
                                }
                                const auto aotMods = eng.aotModules();
                                job.aotModules.reserve(aotMods.size());
                                for (keel::usize i = 0u; i < aotMods.size(); ++i) {
                                    job.aotModules.push_back(aotMods[i].clone());
                                }
                                state->asyncQueue.push_back(keel::move(job));
                                state->asyncCv.notify_one();
                                ++state->stats.vmFallbackCalls;
                                return false;
                            }
                        }
                        shouldCompile = true;
                    }
                }
            }

            if (fastFn) return invokeJitFn(fastFn, eng, args, nargout, outs);
            if (!shouldCompile) return false;

            JitCallFn compiledFn = nullptr;
            bool okCompile = false;
            try {
                keel::discard(state->compileOrLoad(sourceText, entryName, paramTypes.as_ref(),
                                                   &compiledFn, eng.aotModules()));
                okCompile = (compiledFn != nullptr);
            } catch (...) {
                okCompile = false;
            }
            {
                keel::LockGuard<keel::Mutex> lock(state->mtx);
                DispatchSlot *slot = state->dispatchSlots.get(slotKeyRef);
                if (!okCompile) {
                    if (slot) slot->uncompilable = true;
                    ++state->stats.compileFailures;
                    ++state->stats.vmFallbackCalls;
                    return false;
                }
                if (slot) slot->nativeFn = compiledFn;
                ++state->stats.nativeCalls;
            }
            return invokeJitFn(compiledFn, eng, args, nargout, outs);
        });
}

void JitSession::detachFromEngine(Engine &engine)
{
    engine.setTieredJitFastHook({});
    engine.setTieredJitHook({});
}

} // namespace numkit::m_codegen::jit
