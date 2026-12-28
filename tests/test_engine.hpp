#pragma once
// modules/m_codegen/tests/test_engine.hpp — Self-contained test Engine & SDK profile for m_codegen tests.

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/memory.h>
#include <keel/smart_ptr.h>

#include <numkit/codegen/aot.hpp>
#include <numkit/codegen/lang_aot_backend.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/io.hpp>
#include <numkit/linalg.hpp>
#include <numkit/m_lang/lang.hpp>
#include <numkit/math.hpp>
#include <numkit/str.hpp>

#include "m_codegen_test_sdk_paths.hpp"

namespace numkit::test_support {

inline void installTestModules(Engine &engine)
{
    m_lang::installLanguageRuntime(engine);
    str::install(engine);
    math::install(engine);
    linalg::install(engine);
    io::install(engine);
}

struct TestEngine : Engine {
    TestEngine() { installTestModules(*this); }
    explicit TestEngine(NamespaceMode mode) { setNamespaceMode(mode); installTestModules(*this); }
    explicit TestEngine(keel::Allocator *mr) : Engine(mr) { installTestModules(*this); }
};

inline keel::UniquePtr<Engine> makeTestEngine(keel::Allocator *mr = nullptr)
{
    auto engine = keel::make_unique<Engine>(mr);
    installTestModules(*engine);
    return engine;
}

inline void appendNonEmptyRefs(keel::Array<keel::String> &dst,
                               const keel::StringRef *items,
                               keel::usize count)
{
    for (keel::usize i = 0u; i < count; ++i) {
        if (!items[i].empty())
            dst.push_back(keel::String::from(items[i]));
    }
}

inline void copyEngineAotModules(const Engine &eng, keel::Array<sys::AotModuleDef> &out)
{
    out.clear();
    const auto mods = eng.aotModules();
    out.reserve(mods.size());
    for (keel::usize i = 0u; i < mods.size(); ++i)
        out.push_back(mods[i].clone());
}

[[nodiscard]] inline codegen::SdkHostProfile testSdkHostProfile()
{
    static constexpr keel::StringRef kSdkIncs[] = {
        NUMKIT_MCG_TEST_SDK_INCS_INIT,
        ""
    };
    static constexpr keel::StringRef kSdkLibs[] = {
        NUMKIT_MCG_TEST_SDK_LIBS_INIT,
        ""
    };
    static constexpr keel::StringRef kDefines[] = {
        "NUMKIT_STR_STATIC=1",
        "NUMKIT_MATH_STATIC=1",
        "NUMKIT_LINALG_STATIC=1",
        "NUMKIT_IO_STATIC=1",
    };
    static constexpr keel::StringRef kHeaders[] = {
        "<numkit/str.hpp>",
        "<numkit/math.hpp>",
        "<numkit/linalg.hpp>",
        "<numkit/io.hpp>",
    };
    static constexpr keel::StringRef kInitStmts[] = {
        "numkit::str::install(eng);",
        "numkit::math::install(eng);",
        "numkit::linalg::install(eng);",
        "numkit::io::install(eng);",
    };

    codegen::SdkHostProfile profile;
    profile.probeHeaderRel = keel::String::from("numkit/math.hpp");
    profile.requiredLib = keel::String::from("numkit_math");
    appendNonEmptyRefs(profile.inTreeIncludeDirs, kSdkIncs, sizeof(kSdkIncs) / sizeof(kSdkIncs[0]));
    appendNonEmptyRefs(profile.linkLibs, kSdkLibs, sizeof(kSdkLibs) / sizeof(kSdkLibs[0]));
    appendNonEmptyRefs(profile.defines, kDefines, sizeof(kDefines) / sizeof(kDefines[0]));
    appendNonEmptyRefs(profile.headers, kHeaders, sizeof(kHeaders) / sizeof(kHeaders[0]));
    appendNonEmptyRefs(profile.engineInitStmts, kInitStmts, sizeof(kInitStmts) / sizeof(kInitStmts[0]));
    return profile;
}

struct TestAotCliHostState {
    keel::UniquePtr<Engine> engine;

    static void ensureEngine(TestAotCliHostState &self)
    {
        if (!self.engine)
            self.engine = makeTestEngine();
    }

    static void initModules(keel::ArrayRef<codegen::AotPackageSpec> requestedPkgs,
                            keel::Array<sys::AotModuleDef> &outModules,
                            void *userData)
    {
        auto *self = static_cast<TestAotCliHostState *>(userData);
        ensureEngine(*self);
        for (keel::usize i = 0u; i < requestedPkgs.size(); ++i) {
            const auto &pkg = requestedPkgs[i];
            if (pkg.name.empty()) continue;
            keel::String lib = self->engine->pluginLoader().findPackageLibrary(pkg.name.as_ref());
            if (lib.empty() && keel::fs_is_file(pkg.name.as_ref()))
                lib = pkg.name.clone();
            if (lib.empty()) {
                throw keel::Exception(
                    keel::format("package '{}' not found for AOT build", pkg.name).c_str());
            }
            if (!self->engine->pluginLoader().loadModule(lib.as_ref(), pkg.alias.as_ref())) {
                throw keel::Exception(
                    keel::format("failed to load package '{}' from '{}'", pkg.name, lib).c_str());
            }
        }
        copyEngineAotModules(*self->engine, outModules);
    }

    static bool autoloadFn(keel::StringRef symbolOrModule,
                           bool isModuleName,
                           keel::Array<sys::AotModuleDef> &ioModules,
                           void *userData)
    {
        auto *self = static_cast<TestAotCliHostState *>(userData);
        if (!self || symbolOrModule.empty())
            return false;
        ensureEngine(*self);
        const keel::usize before = self->engine->aotModules().size();
        if (isModuleName) {
            const keel::String lib = self->engine->pluginLoader().findPackageLibrary(symbolOrModule);
            if (!lib.empty()) {
                try {
                    keel::discard(self->engine->pluginLoader().loadModule(lib.as_ref()));
                } catch (...) {
                    return false;
                }
            }
        } else if (self->engine->namespaceMode() != NamespaceMode::Isolated) {
            try {
                keel::discard(self->engine->pluginLoader().tryAutoLoadForFunction(symbolOrModule));
            } catch (...) {
                return false;
            }
        }
        if (self->engine->aotModules().size() != before) {
            copyEngineAotModules(*self->engine, ioModules);
            return true;
        }
        return false;
    }

    static void initSdkProfile(codegen::SdkHostProfile &outProfile, void *userData)
    {
        keel::unused(userData);
        outProfile = testSdkHostProfile();
    }

    [[nodiscard]] codegen::AotCliHost asCliHost() noexcept
    {
        return codegen::AotCliHost{this, &initModules, &autoloadFn, &initSdkProfile};
    }
};

} // namespace numkit::test_support
