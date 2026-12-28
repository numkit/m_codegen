// src/codegen/aot_backend.cpp
// Implements numkit::codegen::IAotLanguageBackend for .m files, including cross-language foreign module emission.
#include <numkit/codegen/lang_aot_backend.hpp>
#include <numkit/m_codegen/driver.hpp>
#include <numkit/m_codegen/ir.hpp>
#include <numkit/m_codegen/keel_emitter.hpp>
#include <numkit/m_codegen/project_graph.hpp>

#include <keel/exception.h>

namespace numkit::m_codegen {

namespace {

using numkit::codegen::AotCliBuildRequest;
using numkit::codegen::AotTranspileResult;
using numkit::codegen::ForeignAotModuleResult;
using numkit::codegen::ForeignArgSpec;
using numkit::codegen::IAotLanguageBackend;
using numkit::codegen::LowerMode;
using numkit::codegen::aot::CompileResult;

driver::BuildOptions toBuildOpts(const AotCliBuildRequest &req)
{
    driver::BuildOptions o;
    o.mode = req.mode;
    o.targetArch = req.targetArch;
    o.entryName = req.entryName.clone();
    o.exportName = req.exportName.clone();
    o.pluginNamespace = req.pluginNamespace.clone();
    o.searchPaths = req.searchPaths.clone();
    o.paramTypes = driver::parseTypeSpec(req.paramTypesSpec);
    o.aotModules = req.aotModules.clone();
    o.sdkProfile = req.sdkProfile.clone();
    o.autoloadFn = req.autoloadFn;
    o.autoloadCtx = req.autoloadCtx;
    o.emitMain = req.emitMain;
    return o;
}

class AotBackend final : public IAotLanguageBackend
{
public:
    keel::StringRef langId() const noexcept override { return "m"; }
    bool handlesExtension(keel::StringRef ext) const noexcept override
    {
        return ext == ".m" || ext == ".M";
    }

    ForeignAotModuleResult emitForeignModuleToCpp(keel::StringRef filePath,
                                                  keel::ArrayRef<ForeignArgSpec> argSpecs,
                                                  LowerMode mode,
                                                  keel::ArrayRef<sys::AotModuleDef> aotModules,
                                                  numkit::codegen::AotAutoloadFn autoloadFn,
                                                  void *autoloadCtx) const override
    {
        ForeignAotModuleResult res;
        try {
            ProjectOptions popts;
            popts.aotModules.reserve(aotModules.size());
            for (keel::usize i = 0u; i < aotModules.size(); ++i)
                popts.aotModules.push_back(aotModules[i].clone());
            popts.autoloadFn = autoloadFn;
            popts.autoloadCtx = autoloadCtx;
            const ProjectGraph pg = buildProjectGraphFromFile(filePath, popts);
            keel::Array<InferredType> infArgs;
            infArgs.reserve(argSpecs.size());
            for (const auto &sp : argSpecs) {
                if (sp.isRowVector)
                    infArgs.push_back(InferredType::concrete(sp.elemType, Shape::rowVector()));
                else
                    infArgs.push_back(InferredType::scalar(sp.elemType));
            }
            IrModule irMod = lowerProjectToIr(pg, infArgs.as_ref(), mode);
            KeelEmitOptions eopts;
            eopts.mode = mode;
            eopts.emitMain = false;
            const KeelEmitResult em = emitKeelCpp(irMod, eopts);
            res.ok = true;
            res.requiresSdk = em.requiresSdk;
            res.cppSource = em.cppSource.clone();
            res.entryCppName = em.entryCppName.clone();
            res.extraIncludes = em.extraIncludes.clone();
            res.extraIncludeDirs = em.extraIncludeDirs.clone();
            res.extraLinkLibs = em.extraLinkLibs.clone();
            res.extraWasiSrcDirs = em.extraWasiSrcDirs.clone();
        } catch (const keel::Exception &e) {
            res.ok = false;
            res.errorMessage = keel::String::from(e.what());
        }
        return res;
    }

    AotTranspileResult transpileFile(keel::StringRef filePath,
                                     const AotCliBuildRequest &req) const override
    {
        const KeelEmitResult em = driver::transpileFile(filePath, toBuildOpts(req));
        AotTranspileResult out;
        out.cppSource = em.cppSource.clone();
        out.entryCppName = em.entryCppName.clone();
        out.requiresSdk = em.requiresSdk;
        return out;
    }

    CompileResult compileFileToExecutable(keel::StringRef filePath,
                                          keel::StringRef outExePath,
                                          const AotCliBuildRequest &req) const override
    {
        return driver::compileFileToExecutable(filePath, outExePath, toBuildOpts(req));
    }

    CompileResult compileFileToPlugin(keel::StringRef filePath,
                                      keel::StringRef outLibPath,
                                      const AotCliBuildRequest &req) const override
    {
        return driver::compileFileToPlugin(filePath, outLibPath, toBuildOpts(req));
    }
};

} // namespace

void registerAotBackend()
{
    static const AotBackend kBackend;
    numkit::codegen::registerAotLanguageBackend(&kBackend);
}

} // namespace numkit::m_codegen
