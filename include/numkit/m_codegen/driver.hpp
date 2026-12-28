#pragma once
// include/numkit/m_codegen/driver.hpp
//
// Unified pure-keel codegen driver:
//   ProjectGraph -> Typed Lowering IR -> Pure-keel C++20 Emitter -> AOT/Plugin/CLI.

#include <numkit/codegen/aot.hpp>
#include <numkit/m_codegen/ir.hpp>
#include <numkit/m_codegen/keel_emitter.hpp>
#include <numkit/m_codegen/project_graph.hpp>
#include <numkit/m_codegen/type_lattice.hpp>

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ref.h>
#include <keel/string.h>

namespace numkit::m_codegen::driver {

struct BuildOptions {
    numkit::codegen::LowerMode       mode = numkit::codegen::LowerMode::SdkExecutable;
    numkit::codegen::aot::TargetArch targetArch = numkit::codegen::aot::TargetArch::Host;
    keel::String                     entryName;
    keel::String                     exportName;
    keel::String                     pluginNamespace;
    keel::Array<keel::String>        searchPaths;
    keel::Array<InferredType>        paramTypes;
    keel::Array<sys::AotModuleDef>   aotModules;
    numkit::codegen::SdkHostProfile  sdkProfile;
    numkit::codegen::AotAutoloadFn   autoloadFn            = nullptr;
    void                            *autoloadCtx           = nullptr;
    bool                             recursiveSearch       = true;
    bool                             emitMain              = true;

    BuildOptions() noexcept = default;
    BuildOptions(const BuildOptions &o)
        : mode(o.mode), targetArch(o.targetArch), entryName(o.entryName.clone()),
          exportName(o.exportName.clone()),
          pluginNamespace(o.pluginNamespace.clone()),
          searchPaths(o.searchPaths.clone()),
          paramTypes(o.paramTypes.clone()),
          aotModules(o.aotModules.clone()),
          sdkProfile(o.sdkProfile.clone()),
          autoloadFn(o.autoloadFn),
          autoloadCtx(o.autoloadCtx),
          recursiveSearch(o.recursiveSearch),
          emitMain(o.emitMain)
    {}
    BuildOptions &operator=(const BuildOptions &o)
    {
        if (this != &o) {
            mode                  = o.mode;
            targetArch            = o.targetArch;
            entryName             = o.entryName.clone();
            exportName            = o.exportName.clone();
            pluginNamespace       = o.pluginNamespace.clone();
            searchPaths           = o.searchPaths.clone();
            paramTypes            = o.paramTypes.clone();
            aotModules            = o.aotModules.clone();
            sdkProfile            = o.sdkProfile.clone();
            autoloadFn            = o.autoloadFn;
            autoloadCtx           = o.autoloadCtx;
            recursiveSearch       = o.recursiveSearch;
            emitMain              = o.emitMain;
        }
        return *this;
    }
    BuildOptions(BuildOptions &&) noexcept = default;
    BuildOptions &operator=(BuildOptions &&) noexcept = default;
    ~BuildOptions() noexcept = default;
};

[[nodiscard]] numkit::codegen::aot::CompileOptions defaultMSdkCompileOptions(
    const numkit::codegen::SdkHostProfile &hostProfile = {},
    bool forPlugin = false);

[[nodiscard]] keel::Array<InferredType> parseTypeSpec(keel::StringRef spec);

[[nodiscard]] KeelEmitResult transpileFile(keel::StringRef filePath,
                                           const BuildOptions &opts = {});

[[nodiscard]] KeelEmitResult transpileSource(keel::StringRef source,
                                             const BuildOptions &opts = {},
                                             keel::StringRef virtualName = "<source>");

[[nodiscard]] numkit::codegen::aot::CompileResult compileFileToExecutable(keel::StringRef filePath,
                                                         keel::StringRef outExePath,
                                                         const BuildOptions &opts = {});

[[nodiscard]] numkit::codegen::aot::CompileResult compileFileToPlugin(keel::StringRef filePath,
                                                     keel::StringRef outLibPath,
                                                     const BuildOptions &opts = {});

} // namespace numkit::m_codegen::driver

namespace numkit::m_codegen {

void registerAotBackend();

} // namespace numkit::m_codegen
