// tests/codegen/wave_c2_ir_test.cpp — Wave C2 Typed Lowering IR tests.

#include <gtest/gtest.h>

#include <numkit/m_codegen/ir.hpp>
#include <numkit/m_codegen/keel_emitter.hpp>
#include <numkit/m_codegen/project_graph.hpp>

#include <keel/exception.h>
#include <keel/fs.h>
#include <keel/string.h>

namespace {

using namespace numkit::m_codegen;

bool hasStmtKind(const IrStmt *st, IrStmtKind target)
{
    if (!st) return false;
    if (st->kind == target) return true;
    for (const auto &c : st->stmts) {
        if (hasStmtKind(c.get(), target)) return true;
    }
    for (const auto &br : st->branches) {
        if (hasStmtKind(br.body.get(), target)) return true;
    }
    return hasStmtKind(st->elseBody.get(), target);
}

bool hasExprKind(const IrExpr *ex, IrExprKind target)
{
    if (!ex) return false;
    if (ex->kind == target) return true;
    for (const auto &a : ex->args) {
        if (hasExprKind(a.get(), target)) return true;
    }
    for (const auto &row : ex->grid) {
        for (const auto &el : row) {
            if (hasExprKind(el.get(), target)) return true;
        }
    }
    return false;
}

bool stmtHasExprKind(const IrStmt *st, IrExprKind target)
{
    if (!st) return false;
    if (hasExprKind(st->expr.get(), target) || hasExprKind(st->stepExpr.get(), target)
        || hasExprKind(st->stopExpr.get(), target) || hasExprKind(st->rhs.get(), target))
        return true;
    for (const auto &s : st->subs) {
        if (hasExprKind(s.get(), target)) return true;
    }
    for (const auto &c : st->stmts) {
        if (stmtHasExprKind(c.get(), target)) return true;
    }
    for (const auto &br : st->branches) {
        if (hasExprKind(br.cond.get(), target) || stmtHasExprKind(br.body.get(), target))
            return true;
    }
    return stmtHasExprKind(st->elseBody.get(), target);
}

TEST(WaveC2, PureKernelLowersWithoutSdk)
{
    const keel::StringRef src =
        "function y = kernel_main(n)\n"
        "    a = zeros(1, n);\n"
        "    for k = 1:n\n"
        "        a(k) = k * 2.0;\n"
        "    end\n"
        "    y = scale_vec(a, 0.5);\n"
        "end\n"
        "function out = scale_vec(x, f)\n"
        "    out = x * f;\n"
        "end\n";

    ProjectOptions opts;
    opts.entryName = keel::String::from("kernel_main");
    ProjectGraph pg = buildProjectGraphFromSource(src, "kernel_main.m", opts);

    const InferredType entryArgs[1] = {InferredType::scalar(numkit::ValueType::DOUBLE)};
    IrModule mod = lowerProjectToIr(pg, keel::ArrayRef<InferredType>(entryArgs, 1u),
                                    numkit::codegen::LowerMode::PureKeel);

    EXPECT_FALSE(mod.requiresSdk) << mod.dumpSummary().c_str();
    EXPECT_EQ(mod.entryFuncIdx, 0);
    ASSERT_EQ(mod.functions.size(), 2u);
    EXPECT_TRUE(hasStmtKind(mod.functions[0u].body.get(), IrStmtKind::ForRange));
    EXPECT_TRUE(stmtHasExprKind(mod.functions[0u].body.get(), IrExprKind::UserCall));
    EXPECT_FALSE(mod.dumpSummary().empty());
}

TEST(WaveC2, DynamicConstructsLowerToSdkCleanly)
{
    const keel::StringRef src =
        "fname = 'gain';\n"
        "s.(fname) = 10;\n"
        "c = {1, 'hello'};\n"
        "x = double_it(4.0);\n"
        "fprintf('v=%g\\n', x);\n"
        "try\n"
        "    y = x + 1.0;\n"
        "catch err\n"
        "    y = 0.0;\n"
        "end\n"
        "function out = double_it(v)\n"
        "    out = v * 2.0;\n"
        "end\n";

    ProjectGraph pg = buildProjectGraphFromSource(src, "dyn_script.m");
    IrModule mod = lowerProjectToIr(pg, {}, numkit::codegen::LowerMode::SdkExecutable);

    EXPECT_TRUE(mod.requiresSdk);
    EXPECT_FALSE(mod.sdkReasons.empty());
    ASSERT_GE(mod.functions.size(), 2u);
    const IrStmt *entryBody = mod.functions[0u].body.get();
    EXPECT_TRUE(hasStmtKind(entryBody, IrStmtKind::AssignDynField));
    EXPECT_TRUE(stmtHasExprKind(entryBody, IrExprKind::CellLit));
    EXPECT_TRUE(stmtHasExprKind(entryBody, IrExprKind::SdkCall));
    EXPECT_TRUE(hasStmtKind(entryBody, IrStmtKind::TryCatch));
    EXPECT_TRUE(stmtHasExprKind(entryBody, IrExprKind::UserCall));
}

TEST(WaveC2, PureKeelRefusesDynamicWithLineDiagnostic)
{
    const keel::StringRef src =
        "x = 1.0;\n"
        "c = {1, 'hello'};\n";

    ProjectGraph pg = buildProjectGraphFromSource(src, "bad_pure.m");
    bool threw = false;
    keel::String what;
    try {
        keel::discard(lowerProjectToIr(pg, {}, numkit::codegen::LowerMode::PureKeel));
    } catch (const keel::Exception &ex) {
        threw = true;
        what = keel::String::from(ex.what());
    }
    EXPECT_TRUE(threw);
    EXPECT_NE(what.find("line 2"), keel::kInvalidIndex) << what.c_str();
    EXPECT_NE(what.find("cell"), keel::kInvalidIndex) << what.c_str();
}

TEST(WaveC2, PolymorphicMonomorphizationAndClasses)
{
    const auto tmp = keel::fs_temp_dir();
    ASSERT_TRUE(tmp.is_ok());
    const keel::String root = keel::path_join(*tmp, "numkit_wave_c2_poly_cls");
    ASSERT_TRUE(keel::fs_create_dirs(root).is_ok());

    const keel::String demoFile = keel::path_join(root, "demo.m");
    const keel::String valFile  = keel::path_join(root, "ValBox.m");
    const keel::String hdlFile  = keel::path_join(root, "HdlBox.m");

    ASSERT_TRUE(keel::fs_write_text(
                    demoFile,
                    "function r = demo(v)\n"
                    "    a = id_fn(3.0);\n"
                    "    b = id_fn(v);\n"
                    "    vc = ValBox();\n"
                    "    hc = HdlBox();\n"
                    "    r = a + b(1) + vc.read() + hc.read();\n"
                    "end\n"
                    "function out = id_fn(x)\n"
                    "    out = x;\n"
                    "end\n").is_ok());
    ASSERT_TRUE(keel::fs_write_text(
                    valFile,
                    "classdef ValBox\n"
                    "    properties\n"
                    "        k = 1.0;\n"
                    "    end\n"
                    "    methods\n"
                    "        function y = read(obj)\n"
                    "            y = obj.k;\n"
                    "        end\n"
                    "    end\n"
                    "end\n").is_ok());
    ASSERT_TRUE(keel::fs_write_text(
                    hdlFile,
                    "classdef HdlBox < handle\n"
                    "    properties\n"
                    "        k = 2.0;\n"
                    "    end\n"
                    "    methods\n"
                    "        function y = read(obj)\n"
                    "            y = obj.k;\n"
                    "        end\n"
                    "    end\n"
                    "end\n").is_ok());

    ProjectOptions opts;
    opts.entryName = keel::String::from("demo");
    ProjectGraph pg = buildProjectGraphFromFile(demoFile, opts);

    const InferredType entryArgs[1] = {
        InferredType::concrete(numkit::ValueType::DOUBLE, Shape::dims(1u, 4u))
    };
    IrModule mod = lowerProjectToIr(pg, keel::ArrayRef<InferredType>(entryArgs, 1u),
                                    numkit::codegen::LowerMode::PureKeel);

    EXPECT_FALSE(mod.requiresSdk) << mod.dumpSummary().c_str();
    EXPECT_EQ(mod.classes.size(), 2u);
    bool sawVal = false, sawHdl = false;
    for (const auto &cd : mod.classes) {
        if (cd.name == "ValBox") { sawVal = true; EXPECT_FALSE(cd.isHandle); }
        if (cd.name == "HdlBox") { sawHdl = true; EXPECT_TRUE(cd.isHandle); }
    }
    EXPECT_TRUE(sawVal);
    EXPECT_TRUE(sawHdl);

    keel::usize idSpecs = 0u;
    for (const auto &fn : mod.functions) {
        if (fn.sourceName == "id_fn") ++idSpecs;
    }
    EXPECT_EQ(idSpecs, 2u) << mod.dumpSummary().c_str();
    EXPECT_TRUE(stmtHasExprKind(mod.functions[0u].body.get(), IrExprKind::MethodCall));
}

TEST(WaveC2Ir, AotModuleDefBareQualifiedIsolationAndTypeFilter)
{
    numkit::sys::AotModuleDef mod;
    mod.name = keel::String::from("mydsp");
    mod.includes.push_back(keel::String::from("<numkit/mydsp/aot.hpp>"));
    mod.includeDirs.push_back(keel::String::from("C:/dummy/mydsp"));
    mod.linkLibs.push_back(keel::String::from("mydsp_lib"));
    numkit::sys::AotFnDef fn;
    fn.name = keel::String::from("myfft");
    fn.minArgs = 1;
    fn.maxArgs = 1;
    fn.retKind = numkit::sys::AotTypeTag::MatC64;
    fn.cppFuncName = keel::String::from("numkit::mydsp::aot::myfft");
    fn.scope = numkit::ExportScope::CoreBuiltin;
    fn.paramTypes.push_back(numkit::sys::AotTypeTag::MatRealOrComplexF64);
    mod.funcs.push_back(keel::move(fn));

    // 1. Standard core module: bare and qualified calls lower to PureKeel.
    {
        ProjectOptions popts;
        popts.aotModules.push_back(mod.clone());
        const ProjectGraph pg = buildProjectGraphFromSource(
            "function y = run(x)\n"
            "  a = myfft(x);\n"
            "  b = mydsp.myfft(x);\n"
            "  y = real(a) + real(b);\n"
            "end\n",
            "<aot_test>", popts);
        keel::Array<InferredType> ptypes;
        ptypes.push_back(InferredType::concrete(numkit::ValueType::DOUBLE, Shape::rowVector()));
        ASSERT_EQ(pg.aotModules.size(), 1u);
        ASSERT_TRUE(pg.registry.has("myfft"));
        ASSERT_TRUE(pg.registry.has("mydsp.myfft"));
        ASSERT_NE(pg.findBareAotFn("myfft", ptypes.as_ref()).fn, nullptr);
        keel::Array<ArgInfo> ainfos;
        ainfos.push_back(ArgInfo::of(ptypes[0u].clone()));
        const InferredType rtCheck = pg.registry.apply("myfft", ainfos.as_ref());
        ASSERT_TRUE(rtCheck.isConcrete()) << rtCheck.str().c_str();
        const IrModule ir = lowerProjectToIr(pg, ptypes.as_ref(), numkit::codegen::LowerMode::PureKeel);
        EXPECT_FALSE(ir.requiresSdk) << ir.dumpSummary().c_str();
        EXPECT_TRUE(stmtHasExprKind(ir.functions[0u].body.get(), IrExprKind::AotCall));
        KeelEmitOptions eopts;
        eopts.mode = numkit::codegen::LowerMode::PureKeel;
        eopts.emitMain = false;
        const KeelEmitResult em = emitKeelCpp(ir, eopts);
        const keel::usize incPos = em.cppSource.find("#include <numkit/mydsp/aot.hpp>");
        const keel::usize nsPos = em.cppSource.find("namespace {");
        EXPECT_NE(incPos, keel::kInvalidIndex);
        EXPECT_NE(nsPos, keel::kInvalidIndex);
        EXPECT_LT(incPos, nsPos);
        EXPECT_NE(em.cppSource.find("numkit::mydsp::aot::myfft("), keel::kInvalidIndex);
        ASSERT_EQ(em.extraLinkLibs.size(), 1u);
        EXPECT_EQ(em.extraLinkLibs[0u], "mydsp_lib");
    }

    // 2. Non-matching scalar arg falls back to SDK instead of emitting invalid C++.
    {
        ProjectOptions popts;
        popts.aotModules.push_back(mod.clone());
        const ProjectGraph pg = buildProjectGraphFromSource(
            "function y = run()\n"
            "  y = myfft(5.0);\n"
            "end\n",
            "<aot_scalar_reject>", popts);
        const IrModule ir = lowerProjectToIr(pg, {}, numkit::codegen::LowerMode::SdkExecutable);
        EXPECT_TRUE(ir.requiresSdk);
    }

    // 3. Isolated plugin: qualified call stays PureKeel, bare call falls back to SDK.
    {
        numkit::sys::AotModuleDef iso = mod.clone();
        iso.isPlugin = true;
        iso.isIsolated = true;
        ProjectOptions popts;
        popts.aotModules.push_back(iso.clone());
        const ProjectGraph pgQual = buildProjectGraphFromSource(
            "function y = run(x)\n"
            "  y = real(mydsp.myfft(x));\n"
            "end\n", "<aot_iso_qual>", popts);
        keel::Array<InferredType> ptypes;
        ptypes.push_back(InferredType::concrete(numkit::ValueType::DOUBLE, Shape::rowVector()));
        EXPECT_FALSE(lowerProjectToIr(pgQual, ptypes.as_ref(), numkit::codegen::LowerMode::PureKeel).requiresSdk);

        const ProjectGraph pgBare = buildProjectGraphFromSource(
            "function y = run(x)\n"
            "  y = real(myfft(x));\n"
            "end\n", "<aot_iso_bare>", popts);
        EXPECT_TRUE(lowerProjectToIr(pgBare, ptypes.as_ref(), numkit::codegen::LowerMode::SdkExecutable).requiresSdk);
    }
}

} // namespace
