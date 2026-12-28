// src/codegen/project_graph.cpp — see numkit/codegen/project_graph.hpp.

#include <numkit/m_codegen/project_graph.hpp>

#include <numkit/m_lang/lexer.hpp>
#include <numkit/m_lang/parser.hpp>

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>

namespace numkit::m_codegen {
using namespace numkit::m_lang;

namespace {

bool isMFile(keel::StringRef name) noexcept
{
    return name.size() > 2u && name[name.size() - 2u] == '.'
           && (name[name.size() - 1u] == 'm' || name[name.size() - 1u] == 'M');
}

keel::String stripExtension(keel::StringRef fileName)
{
    if (isMFile(fileName))
        return keel::String::from(fileName.substr(0u, fileName.size() - 2u));
    return keel::String::from(fileName);
}

void indexSearchDirectory(keel::StringRef dir, bool recursive,
                          keel::usize maxFiles,
                          keel::HashMap<keel::String, keel::String> &fileIndex)
{
    if (dir.empty() || !keel::fs_is_dir(dir)) return;
    auto visit = [&](const keel::DirEntry &entry) -> bool {
        if (fileIndex.size() >= maxFiles) return false;
        if (!entry.is_file || !isMFile(entry.name)) return true;
        const keel::String stem = stripExtension(entry.name);
        if (!fileIndex.contains(stem))
            fileIndex.put(stem.clone(), keel::String::from(entry.full_path));
        return true;
    };
    if (recursive) {
        keel::discard(keel::fs_walk_dir(dir, visit));
    } else {
        keel::discard(keel::fs_read_dir(dir, visit));
    }
}

void collectReferencedSymbols(const ASTNode &node, keel::Array<keel::String> &out,
                              keel::HashSet<keel::String> &seen)
{
    auto record = [&](keel::StringRef name) {
        if (name.empty() || seen.contains(name)) return;
        seen.insert(keel::String::from(name));
        out.push_back(keel::String::from(name));
    };

    if (node.type == NodeType::CALL && !node.children.empty() && node.children[0]) {
        const ASTNode &callee = *node.children[0];
        if (callee.type == NodeType::IDENTIFIER)
            record(callee.strValue);
    } else if (node.type == NodeType::COMMAND_CALL && !node.strValue.empty()) {
        record(node.strValue);
    } else if (node.type == NodeType::ANON_FUNC && !node.strValue.empty()) {
        record(node.strValue);
    }

    for (const auto &c : node.children)
        if (c) collectReferencedSymbols(*c, out, seen);
    for (const auto &br : node.branches) {
        if (br.cond) collectReferencedSymbols(*br.cond, out, seen);
        if (br.body) collectReferencedSymbols(*br.body, out, seen);
    }
    if (node.elseBranch)
        collectReferencedSymbols(*node.elseBranch, out, seen);
}

void collectClassesPermissive(const ASTNode &node, ProjectGraph &pg)
{
    if (node.type == NodeType::CLASSDEF_DEF) {
        const keel::String refusal = classRefusalReason(node);
        if (!refusal.empty()) {
            pg.dynamicClassNames.insert(node.strValue.clone());
            pg.diagnostics.push_back(
                keel::format("class '{}' routed to dynamic mode: {}", node.strValue, refusal));
            return;
        }
        try {
            pg.classes.add(buildClassInfo(node, keel::as<keel::i32>(pg.classes.size()),
                                          pg.registry));
        } catch (const keel::Exception &ex) {
            pg.dynamicClassNames.insert(node.strValue.clone());
            pg.diagnostics.push_back(
                keel::format("class '{}' routed to dynamic mode: {}", node.strValue, ex.what()));
        }
        return;
    }
    for (const auto &c : node.children)
        if (c) collectClassesPermissive(*c, pg);
}

ParsedUnit parseUnit(keel::StringRef path, keel::StringRef source, bool isEntry)
{
    ParsedUnit u;
    u.path    = keel::String::from(path);
    u.source  = keel::String::from(source);
    u.isEntry = isEntry;
    Lexer  lex(u.source.as_ref());
    Parser parser(lex.tokenize());
    u.root = parser.parse();
    if (!u.root)
        throw keel::Exception(keel::format("project graph: failed to parse '{}'", path).c_str());
    return u;
}

void populateEntry(ProjectGraph &pg, const ProjectOptions &opts)
{
    if (pg.units.empty() || !pg.units[0u].root)
        throw keel::Exception("project graph: missing entry unit");
    ParsedUnit &entry = pg.units[0u];

    if (!opts.entryName.empty()) {
        if (const ASTNode *fn = pg.functions.find(opts.entryName)) {
            pg.entryKind = EntryKind::Function;
            pg.entryName = opts.entryName.clone();
            pg.entryNode = fn;
            return;
        }
        throw keel::Exception(
            keel::format("project graph: entry function '{}' not found", opts.entryName).c_str());
    }

    // Collect top-level executable statements (if any) into a synthetic script function.
    bool hasTopLevelStmt = false;
    const ASTNode *firstFunc = nullptr;
    if (entry.root->type == NodeType::BLOCK) {
        for (const auto &c : entry.root->children) {
            if (!c) continue;
            if (c->type == NodeType::FUNCTION_DEF) {
                if (!firstFunc) firstFunc = c.get();
            } else if (c->type != NodeType::CLASSDEF_DEF) {
                hasTopLevelStmt = true;
            }
        }
    }

    if (hasTopLevelStmt) {
        pg.entryKind = EntryKind::Script;
        pg.entryName = stripExtension(keel::path_basename(entry.path));
        if (pg.entryName.empty() || pg.entryName == "<source>")
            pg.entryName = keel::String::from("numkit_script_main");
        auto body = keel::make_unique<ASTNode>();
        body->type = NodeType::BLOCK;
        for (auto &c : entry.root->children) {
            if (c && c->type != NodeType::FUNCTION_DEF && c->type != NodeType::CLASSDEF_DEF)
                body->children.push_back(keel::move(c));
        }
        pg.syntheticScriptFn.type     = NodeType::FUNCTION_DEF;
        pg.syntheticScriptFn.strValue = pg.entryName.clone();
        pg.syntheticScriptFn.children.push_back(keel::move(body));
        pg.entryNode = &pg.syntheticScriptFn;
    } else if (firstFunc) {
        pg.entryKind = EntryKind::Function;
        pg.entryName = firstFunc->strValue.clone();
        pg.entryNode = firstFunc;
    } else {
        pg.entryKind = EntryKind::Script;
        pg.entryName = keel::String::from("numkit_script_main");
        auto body = keel::make_unique<ASTNode>();
        body->type = NodeType::BLOCK;
        pg.syntheticScriptFn.type     = NodeType::FUNCTION_DEF;
        pg.syntheticScriptFn.strValue = pg.entryName.clone();
        pg.syntheticScriptFn.children.push_back(keel::move(body));
        pg.entryNode = &pg.syntheticScriptFn;
    }
}

void collectReferencedModulePrefixes(const ASTNode &node,
                                     keel::Array<keel::String> &out,
                                     keel::HashSet<keel::String> &seen)
{
    if (node.type == NodeType::CALL && !node.children.empty() && node.children[0]
        && node.children[0]->type == NodeType::FIELD_ACCESS
        && !node.children[0]->children.empty() && node.children[0]->children[0]
        && node.children[0]->children[0]->type == NodeType::IDENTIFIER) {
        const keel::StringRef prefix = node.children[0]->children[0]->strValue.as_ref();
        if (!prefix.empty() && !seen.contains(prefix)) {
            seen.insert(keel::String::from(prefix));
            out.push_back(keel::String::from(prefix));
        }
    }
    for (const auto &c : node.children)
        if (c) collectReferencedModulePrefixes(*c, out, seen);
    for (const auto &br : node.branches) {
        if (br.cond) collectReferencedModulePrefixes(*br.cond, out, seen);
        if (br.body) collectReferencedModulePrefixes(*br.body, out, seen);
    }
    if (node.elseBranch)
        collectReferencedModulePrefixes(*node.elseBranch, out, seen);
}

bool aotParamMatchesInferred(sys::AotTypeTag tag, const InferredType &t) noexcept
{
    if (tag == sys::AotTypeTag::Any) return t.isConcrete();
    if (!t.isConcrete() || t.isStruct() || t.isObject()) return false;
    switch (tag) {
    case sys::AotTypeTag::MatRealOrComplexF64:
        return !t.shape.isScalar() && (t.dtype == ValueType::DOUBLE || t.dtype == ValueType::COMPLEX);
    case sys::AotTypeTag::MatF64:
        return !t.shape.isScalar() && t.dtype == ValueType::DOUBLE;
    case sys::AotTypeTag::MatF32:
        return !t.shape.isScalar() && t.dtype == ValueType::SINGLE;
    case sys::AotTypeTag::MatC64:
        return !t.shape.isScalar() && t.dtype == ValueType::COMPLEX;
    case sys::AotTypeTag::MatC32:
        return !t.shape.isScalar() && t.dtype == ValueType::COMPLEX_SINGLE;
    case sys::AotTypeTag::MatI64:
        return !t.shape.isScalar() && t.dtype == ValueType::INT64;
    case sys::AotTypeTag::MatBool:
        return !t.shape.isScalar() && t.dtype == ValueType::LOGICAL;
    case sys::AotTypeTag::ScalarNumeric:
    case sys::AotTypeTag::F64:
    case sys::AotTypeTag::F32:
    case sys::AotTypeTag::I64:
        return t.shape.isScalar() && t.dtype != ValueType::COMPLEX
               && t.dtype != ValueType::COMPLEX_SINGLE
               && t.dtype != ValueType::STRING
               && t.dtype != ValueType::CHAR;
    case sys::AotTypeTag::Bool:
        return t.shape.isScalar() && t.dtype == ValueType::LOGICAL;
    case sys::AotTypeTag::Str:
        return t.dtype == ValueType::STRING;
    default:
        return false;
    }
}

bool aotFnMatchesArgTypes(const sys::AotFnDef &fn, keel::ArrayRef<InferredType> argTypes) noexcept
{
    if (!fn.acceptsArity(argTypes.size())) return false;
    for (keel::usize i = 0u; i < argTypes.size(); ++i) {
        if (i < fn.paramTypes.size()) {
            if (!aotParamMatchesInferred(fn.paramTypes[i], argTypes[i]))
                return false;
        } else if (!argTypes[i].isConcrete()) {
            return false;
        }
    }
    return true;
}

bool aotFnMatchesArgInfos(const sys::AotFnDef &fn, keel::ArrayRef<ArgInfo> args) noexcept
{
    if (!fn.acceptsArity(args.size())) return false;
    for (keel::usize i = 0u; i < args.size(); ++i) {
        if (i < fn.paramTypes.size()) {
            if (!aotParamMatchesInferred(fn.paramTypes[i], args[i].type))
                return false;
        } else if (!args[i].type.isConcrete()) {
            return false;
        }
    }
    return true;
}

InferredType inferAotReturnType(const sys::AotFnDef &fn, keel::ArrayRef<ArgInfo> args)
{
    auto shapeForMatOut = [&]() -> Shape {
        if (args.size() >= 1u && (fn.i64ArgMask & 1u) != 0u) {
            if (args[0u].constant.isKnown() && args[0u].constant.value >= 0.0)
                return Shape::dims(keel::as<keel::usize>(args[0u].constant.value), 1u);
            return Shape::colVector();
        }
        if (args.size() == 1u && !args[0u].type.shape.isScalar())
            return args[0u].type.shape.clone();
        return Shape::unknown();
    };
    switch (fn.retKind) {
    case sys::AotTypeTag::MatC64:  return InferredType::concrete(ValueType::COMPLEX, shapeForMatOut());
    case sys::AotTypeTag::MatC32:  return InferredType::concrete(ValueType::COMPLEX_SINGLE, shapeForMatOut());
    case sys::AotTypeTag::MatF64:  return InferredType::concrete(ValueType::DOUBLE, shapeForMatOut());
    case sys::AotTypeTag::MatF32:  return InferredType::concrete(ValueType::SINGLE, shapeForMatOut());
    case sys::AotTypeTag::MatI64:  return InferredType::concrete(ValueType::INT64, shapeForMatOut());
    case sys::AotTypeTag::MatBool: return InferredType::concrete(ValueType::LOGICAL, shapeForMatOut());
    case sys::AotTypeTag::F64:     return InferredType::scalar(ValueType::DOUBLE);
    case sys::AotTypeTag::F32:     return InferredType::scalar(ValueType::SINGLE);
    case sys::AotTypeTag::I64:     return InferredType::scalar(ValueType::INT64);
    case sys::AotTypeTag::Bool:    return InferredType::scalar(ValueType::LOGICAL);
    case sys::AotTypeTag::Str:     return InferredType::concrete(ValueType::STRING, Shape::scalar());
    case sys::AotTypeTag::Void:    return InferredType::scalar(ValueType::EMPTY);
    default:                       return InferredType::dynamic();
    }
}

bool hasAotModuleNamed(keel::ArrayRef<sys::AotModuleDef> mods, keel::StringRef name) noexcept
{
    for (keel::usize i = 0u; i < mods.size(); ++i) {
        if (mods[i].name == name) return true;
    }
    return false;
}

bool isExportedBareByAotModules(keel::ArrayRef<sys::AotModuleDef> mods, keel::StringRef fnName) noexcept
{
    for (keel::usize i = 0u; i < mods.size(); ++i) {
        if (mods[i].isIsolated) continue;
        for (const auto &fn : mods[i].funcs) {
            if (fn.name == fnName && (mods[i].isPlugin || fn.scope == ExportScope::CoreBuiltin))
                return true;
        }
    }
    return false;
}

void registerAotModuleTransfers(ProjectGraph &pg)
{
    auto addOverloadTransfer = [&](keel::StringRef key, keel::Array<sys::AotFnDef> overloads) {
        pg.registry.add(key, [overloads = keel::move(overloads)](keel::ArrayRef<ArgInfo> args) -> InferredType {
            for (const auto &fn : overloads) {
                if (aotFnMatchesArgInfos(fn, args))
                    return inferAotReturnType(fn, args);
            }
            return InferredType::dynamic();
        });
    };

    keel::HashMap<keel::String, keel::Array<sys::AotFnDef>> qualMap;
    keel::HashMap<keel::String, keel::Array<sys::AotFnDef>> bareCoreMap;
    keel::HashMap<keel::String, keel::Array<sys::AotFnDef>> barePlugMap;

    for (const auto &mod : pg.aotModules) {
        for (const auto &fn : mod.funcs) {
            const keel::String qualKey = keel::format("{}.{}", mod.name, fn.name);
            qualMap.get_or_insert(qualKey, keel::Array<sys::AotFnDef>{}).push_back(fn.clone());
            if (!mod.isIsolated) {
                if (!mod.isPlugin && fn.scope == ExportScope::CoreBuiltin) {
                    bareCoreMap.get_or_insert(fn.name.clone(), keel::Array<sys::AotFnDef>{}).push_back(fn.clone());
                } else if (mod.isPlugin) {
                    barePlugMap.get_or_insert(fn.name.clone(), keel::Array<sys::AotFnDef>{}).push_back(fn.clone());
                }
            }
        }
    }

    for (auto [k, list] : qualMap) {
        if (!pg.registry.has(k)) addOverloadTransfer(k.as_ref(), keel::move(list));
    }
    for (auto [k, list] : bareCoreMap) {
        if (!pg.registry.has(k)) addOverloadTransfer(k.as_ref(), keel::move(list));
    }
    for (auto [k, list] : barePlugMap) {
        if (!pg.registry.has(k)) addOverloadTransfer(k.as_ref(), keel::move(list));
    }
}

ProjectGraph buildProjectGraphImpl(keel::StringRef entryPath,
                                   keel::StringRef entrySource,
                                   const ProjectOptions &opts)
{
    ProjectGraph pg;
    pg.aotModules = opts.aotModules.clone();
    registerStandardTransfers(pg.registry);

    // Build file index from search paths (plus entry directory when on disk).
    keel::HashMap<keel::String, keel::String> fileIndex;
    for (const auto &sp : opts.searchPaths)
        indexSearchDirectory(sp, opts.recursive, opts.maxFiles, fileIndex);

    keel::HashSet<keel::String> loadedPaths;
    const keel::String normEntry = keel::path_normalize(entryPath);
    loadedPaths.insert(normEntry.clone());

    pg.units.push_back(parseUnit(entryPath, entrySource, /*isEntry=*/true));

    // Seed symbol queue with calls found in the entry unit.
    keel::Array<keel::String>   worklist;
    keel::HashSet<keel::String> seenSyms;
    collectReferencedSymbols(*pg.units[0u].root, worklist, seenSyms);

    // Collect local definitions from the entry unit so we don't re-load it.
    collectFunctions(*pg.units[0u].root, pg.functions);

    keel::usize cursor = 0u;
    while (cursor < worklist.size() && pg.units.size() < opts.maxFiles) {
        const keel::String sym = worklist[cursor++].clone();
        if (pg.functions.has(sym) || pg.classes.has(sym) || pg.dynamicClassNames.contains(sym))
            continue;
        if (pg.registry.has(sym))
            continue;

        const keel::String *candPath = fileIndex.get(sym);
        if (!candPath) {
            pg.unresolvedCalls.push_back(sym.clone());
            continue;
        }
        const keel::String normCand = keel::path_normalize(*candPath);
        if (loadedPaths.contains(normCand))
            continue;

        auto textRes = keel::fs_read_text(*candPath);
        if (textRes.is_err()) {
            pg.diagnostics.push_back(
                keel::format("project graph: failed to read '{}': {}",
                             *candPath, keel::error_message(textRes.error())));
            continue;
        }
        loadedPaths.insert(normCand.clone());
        try {
            ParsedUnit u = parseUnit(*candPath, textRes->as_ref(), /*isEntry=*/false);
            collectFunctions(*u.root, pg.functions);
            collectReferencedSymbols(*u.root, worklist, seenSyms);
            pg.units.push_back(keel::move(u));
        } catch (const keel::Exception &ex) {
            pg.diagnostics.push_back(keel::String::from(ex.what()));
        }
    }

    // Collect classes permissively across all parsed units.
    for (const auto &u : pg.units) {
        if (u.root) collectClassesPermissive(*u.root, pg);
    }

    // Optional lazy plugin autoloading for CLI/cross-language AOT.
    if (opts.autoloadFn != nullptr) {
        keel::Array<keel::String> modPrefixes;
        keel::HashSet<keel::String> seenMods;
        for (const auto &u : pg.units) {
            if (u.root) collectReferencedModulePrefixes(*u.root, modPrefixes, seenMods);
        }
        for (const auto &mp : modPrefixes) {
            if (!hasAotModuleNamed(pg.aotModules.as_ref(), mp.as_ref()) && !pg.classes.has(mp))
                keel::discard(opts.autoloadFn(mp.as_ref(), /*isModuleName=*/true, pg.aotModules, opts.autoloadCtx));
        }
        for (const auto &sym : pg.unresolvedCalls) {
            if (!pg.functions.has(sym) && !pg.classes.has(sym) && !pg.registry.has(sym)
                && !isExportedBareByAotModules(pg.aotModules.as_ref(), sym.as_ref())) {
                keel::discard(opts.autoloadFn(sym.as_ref(), /*isModuleName=*/false, pg.aotModules, opts.autoloadCtx));
            }
        }
    }

    if (!pg.aotModules.empty())
        registerAotModuleTransfers(pg);

    registerUserFunctions(pg.registry, pg.functions);
    if (pg.classes.size() > 0u) {
        registerClassMethods(pg.registry, pg.classes);
        registerClassConstructors(pg.registry, pg.classes);
    }

    populateEntry(pg, opts);
    return pg;
}

} // namespace

namespace {

bool astContainsNode(const ASTNode &root, const ASTNode *target) noexcept
{
    if (&root == target) return true;
    for (const auto &c : root.children)
        if (c && astContainsNode(*c, target)) return true;
    for (const auto &br : root.branches) {
        if (br.cond && astContainsNode(*br.cond, target)) return true;
        if (br.body && astContainsNode(*br.body, target)) return true;
    }
    if (root.elseBranch && astContainsNode(*root.elseBranch, target)) return true;
    return false;
}

} // namespace

ResolvedAotFn ProjectGraph::findQualifiedAotFn(
    keel::StringRef modName, keel::StringRef fnName,
    keel::ArrayRef<InferredType> argTypes) const noexcept
{
    for (const auto &mod : aotModules) {
        if (mod.name != modName) continue;
        for (const auto &fn : mod.funcs) {
            if (fn.name == fnName && aotFnMatchesArgTypes(fn, argTypes))
                return ResolvedAotFn{&mod, &fn};
        }
    }
    return {};
}

ResolvedAotFn ProjectGraph::findBareAotFn(
    keel::StringRef fnName,
    keel::ArrayRef<InferredType> argTypes) const noexcept
{
    for (const auto &mod : aotModules) {
        if (mod.isPlugin || mod.isIsolated) continue;
        for (const auto &fn : mod.funcs) {
            if (fn.scope == ExportScope::CoreBuiltin && fn.name == fnName && aotFnMatchesArgTypes(fn, argTypes))
                return ResolvedAotFn{&mod, &fn};
        }
    }
    for (const auto &mod : aotModules) {
        if (!mod.isPlugin || mod.isIsolated) continue;
        for (const auto &fn : mod.funcs) {
            if (fn.name == fnName && aotFnMatchesArgTypes(fn, argTypes))
                return ResolvedAotFn{&mod, &fn};
        }
    }
    return {};
}

keel::String ProjectGraph::findFunctionUnitPath(const ASTNode *fnDef) const
{
    if (!fnDef) return {};
    if (fnDef == &syntheticScriptFn) {
        const ParsedUnit *eu = entryUnit();
        return eu ? eu->path.clone() : keel::String{};
    }
    for (const auto &u : units) {
        if (u.root && astContainsNode(*u.root, fnDef))
            return u.path.clone();
    }
    return {};
}

ProjectGraph buildProjectGraphFromFile(keel::StringRef entryFilePath,
                                       const ProjectOptions &opts)
{
    auto textRes = keel::fs_read_text(entryFilePath);
    if (textRes.is_err())
        throw keel::Exception(
            keel::format("project graph: cannot read entry file '{}': {}",
                         entryFilePath, keel::error_message(textRes.error())).c_str());

    ProjectOptions effective = opts;
    const keel::String entryDir = keel::String::from(keel::path_dirname(entryFilePath));
    if (!entryDir.empty() && entryDir != ".") {
        bool hasDir = false;
        for (const auto &d : effective.searchPaths) {
            if (d == entryDir) { hasDir = true; break; }
        }
        if (!hasDir)
            effective.searchPaths.push_back(entryDir.clone());
    }
    return buildProjectGraphImpl(entryFilePath, textRes->as_ref(), effective);
}

ProjectGraph buildProjectGraphFromSource(keel::StringRef source,
                                         keel::StringRef virtualName,
                                         const ProjectOptions &opts)
{
    return buildProjectGraphImpl(virtualName, source, opts);
}

} // namespace numkit::m_codegen
