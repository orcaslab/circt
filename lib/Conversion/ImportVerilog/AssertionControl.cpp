//===- AssertionControl.cpp - Assertion control tasks ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `$assertoff`, `$asserton` and `$assertkill` (IEEE 1800-2017 § 20.12) turn
// the checking of assertions off and on, either of all of them or of those in
// the scopes they list, down a number of levels of hierarchy, or of single
// assertions they name. Which assertions a call controls depends on the
// instance it runs in, as its scope arguments are names relative to it.
//
// The importer finds, for every instance of every assertion, the calls that
// control it, and gives the assertions controlled by the same calls one
// enable flag, a global variable that is set by these calls and gates the
// assertions: a disabled assertion starts no new attempt. Two instances of a
// module body whose assertions, or whose sub-instances' assertions, belong to
// different flags get different lowerings of the body.
//
// `$assertkill` also aborts the attempts in progress. Gating the start of an
// attempt is all an immediate assertion has; a deferred assertion's report
// already queued at the call still matures.
//
//===----------------------------------------------------------------------===//

#include "ImportVerilogInternals.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/parsing/KnownSystemName.h"
#include <map>

using namespace circt;
using namespace ImportVerilog;
using ksn = slang::parsing::KnownSystemName;

namespace {

/// Whether `call` is one of the assertion control tasks this file lowers.
static std::optional<ksn>
getAssertionControl(const slang::ast::CallExpression &call) {
  auto *info =
      std::get_if<slang::ast::CallExpression::SystemCallInfo>(&call.subroutine);
  if (!info)
    return std::nullopt;
  auto id = info->subroutine->knownNameId;
  if (id == ksn::AssertOn || id == ksn::AssertOff || id == ksn::AssertKill)
    return id;
  return std::nullopt;
}

/// An assertion or an assertion control call in a body, with the innermost
/// named scope around it.
struct ScannedItem {
  const slang::ast::Statement *assertion = nullptr;
  const slang::ast::CallExpression *call = nullptr;
  const slang::ast::Symbol *scope = nullptr;
  /// In a function or task, lowered once for all the instances of the body.
  bool inSubroutine = false;
};

/// The assertions, calls and instances of one canonical body, in AST order.
struct BodyScan {
  SmallVector<ScannedItem> items;
  SmallVector<const slang::ast::InstanceSymbol *> instances;
  bool hasCalls = false;
};

struct Scanner
    : public slang::ast::ASTVisitor<Scanner, slang::ast::VisitFlags::AllGood> {
  BodyScan &scan;
  SmallVector<const slang::ast::Symbol *> scopes;
  unsigned subroutineDepth = 0;

  explicit Scanner(BodyScan &scan) : scan(scan) {}

  void add(const slang::ast::Statement *assertion,
           const slang::ast::CallExpression *call) {
    scan.items.push_back({assertion, call,
                          scopes.empty() ? nullptr : scopes.back(),
                          subroutineDepth > 0});
  }

  void handle(const slang::ast::InstanceSymbol &inst) {
    scan.instances.push_back(&inst);
  }
  void handle(const slang::ast::GenerateBlockSymbol &block) {
    if (block.isUninstantiated)
      return;
    scopes.push_back(&block);
    visitDefault(block);
    scopes.pop_back();
  }
  void handle(const slang::ast::SubroutineSymbol &subroutine) {
    scopes.push_back(&subroutine);
    ++subroutineDepth;
    visitDefault(subroutine);
    --subroutineDepth;
    scopes.pop_back();
  }
  void handle(const slang::ast::BlockStatement &block) {
    bool named = block.blockSymbol && !block.blockSymbol->name.empty();
    if (named)
      scopes.push_back(block.blockSymbol);
    visitDefault(block);
    if (named)
      scopes.pop_back();
  }
  void handle(const slang::ast::ImmediateAssertionStatement &stmt) {
    add(&stmt, nullptr);
    visitDefault(stmt);
  }
  void handle(const slang::ast::ConcurrentAssertionStatement &stmt) {
    add(&stmt, nullptr);
    visitDefault(stmt);
  }
  void handle(const slang::ast::CallExpression &call) {
    if (getAssertionControl(call)) {
      add(nullptr, &call);
      scan.hasCalls = true;
    }
    visitDefault(call);
  }
};

/// Whether hierarchical path `path` is `scope` or lies below it.
static bool isWithin(StringRef path, StringRef scope) {
  if (!path.starts_with(scope))
    return false;
  if (path.size() == scope.size())
    return true;
  char next = path[scope.size()];
  return next == '.' || next == '[';
}

/// One instance of a module body in the design, or the packages (no body).
struct Occurrence {
  const slang::ast::InstanceSymbol *inst = nullptr;
  const slang::ast::InstanceBodySymbol *body = nullptr;
  std::string path;
  int parent = -1;
  /// The items of the body and of the interfaces it instantiates, in order.
  SmallVector<unsigned> items;
  /// The module instances in the body, in order, and their occurrences.
  SmallVector<std::pair<const slang::ast::InstanceSymbol *, unsigned>> children;
  unsigned spec = 0;
};

/// One instance of a scanned item.
struct ItemOccurrence {
  ScannedItem item;
  int occurrence;
  /// The path of the innermost named scope around the item.
  std::string scope;
  /// For a call: who it controls. No scopes and no levels: all assertions.
  bool all = false;
  unsigned levels = 0;
  SmallVector<std::string> targets;
  /// For an assertion: its class, or -1 if no call controls it. For a call:
  /// the classes it sets.
  int cls = -1;
  SmallVector<unsigned> classes;
};

struct Analysis {
  Context &context;
  /// (A map whose entries stay in place: the walk recurses while it holds
  /// one.)
  std::map<const slang::ast::InstanceBodySymbol *, BodyScan> scans;
  /// The hierarchical path of each canonical body's instance.
  DenseMap<const slang::ast::InstanceBodySymbol *, std::string> canonicalPaths;
  std::vector<Occurrence> occurrences;
  std::vector<ItemOccurrence> items;
  SmallVector<unsigned> roots;

  explicit Analysis(Context &context) : context(context) {}

  BodyScan &scanBody(const slang::ast::InstanceBodySymbol &body) {
    auto [it, inserted] = scans.try_emplace(&body);
    if (inserted) {
      Scanner scanner(it->second);
      body.visit(scanner);
      canonicalPaths[&body] = body.parentInstance->getHierarchicalPath();
    }
    return it->second;
  }

  /// The path of `symbol` in the instance at `path` of the canonical body
  /// whose instance is at `canonical`: the symbol's own path if it is not in
  /// that body.
  static std::string relocate(const slang::ast::Symbol &symbol,
                              StringRef canonical, StringRef path) {
    auto own = symbol.getHierarchicalPath();
    if (!isWithin(own, canonical))
      return own;
    return (path + StringRef(own).drop_front(canonical.size())).str();
  }

  void addItems(Occurrence &occ, unsigned index, BodyScan &scan,
                StringRef canonical, StringRef path) {
    for (auto &item : scan.items) {
      ItemOccurrence entry;
      entry.item = item;
      entry.occurrence = index;
      entry.scope =
          item.scope ? relocate(*item.scope, canonical, path) : path.str();
      occ.items.push_back(items.size());
      items.push_back(std::move(entry));
    }
  }

  /// Record the occurrence of `inst` under `parent` and, recursively, of its
  /// sub-instances. Interfaces add their items to the module that expands
  /// them.
  void walk(const slang::ast::InstanceSymbol &inst, int parent,
            std::string path) {
    // The body converted for the instance: bodies grouped by the instance
    // deduplication are scanned as their group's representative, whose
    // statements the specialization refers to.
    auto *body = context.getDedupRep(getCanonicalBody(inst));
    unsigned index = occurrences.size();
    occurrences.push_back({});
    occurrences[index].inst = &inst;
    occurrences[index].body = body;
    occurrences[index].path = path;
    occurrences[index].parent = parent;
    SmallVector<std::pair<const slang::ast::InstanceBodySymbol *, std::string>>
        bodies{{body, path}};
    for (unsigned i = 0; i < bodies.size(); ++i) {
      auto [current, currentPath] = bodies[i];
      auto &scan = scanBody(*current);
      auto canonical = canonicalPaths.lookup(current);
      addItems(occurrences[index], index, scan, canonical, currentPath);
      for (auto *child : scan.instances) {
        auto childPath = relocate(*child, canonical, currentPath);
        auto *childBody = getCanonicalBody(*child);
        if (childBody->getDefinition().definitionKind ==
            slang::ast::DefinitionKind::Interface) {
          bodies.push_back({childBody, childPath});
          continue;
        }
        unsigned childIndex = occurrences.size();
        occurrences[index].children.push_back({child, childIndex});
        walk(*child, index, childPath);
      }
    }
  }

  /// Read the arguments of the call at `entry`: the levels and the paths of
  /// the scopes and assertions in the instance the call runs in.
  LogicalResult resolveCall(ItemOccurrence &entry) {
    auto &call = *entry.item.call;
    auto args = call.arguments();
    if (args.empty()) {
      entry.all = true;
      return success();
    }
    auto loc = context.convertLocation(call.sourceRange);
    auto levels = context.evaluateConstant(*args[0]);
    if (!levels.isInteger() || levels.integer().isNegative())
      return mlir::emitError(loc)
             << "the levels of `" << StringRef(call.getSubroutineName())
             << "` must be a constant non-negative integer";
    entry.levels = levels.integer().as<unsigned>().value_or(0);
    std::string canonical, path;
    if (entry.occurrence >= 0) {
      auto &occ = occurrences[entry.occurrence];
      canonical = canonicalPaths.lookup(occ.body);
      path = occ.path;
    }
    for (auto *arg : args.subspan(1)) {
      auto *symbolArg = arg->as_if<slang::ast::ArbitrarySymbolExpression>();
      if (!symbolArg)
        return mlir::emitError(context.convertLocation(arg->sourceRange))
               << "unsupported argument of `"
               << StringRef(call.getSubroutineName())
               << "`: expected a scope or an assertion";
      entry.targets.push_back(
          entry.occurrence >= 0 ? relocate(*symbolArg->symbol, canonical, path)
                                : symbolArg->symbol->getHierarchicalPath());
    }
    // Without scopes, the levels count from the top-level instances.
    if (entry.targets.empty())
      for (auto root : roots)
        entry.targets.push_back(occurrences[root].path);
    return success();
  }

  /// Whether the call at `call` controls the assertion at `assertion`.
  bool controls(const ItemOccurrence &call, const ItemOccurrence &assertion) {
    if (call.all)
      return true;
    // Assertions outside of the hierarchy are only in the whole design.
    if (assertion.occurrence < 0)
      return call.levels == 0 && call.item.call->arguments().size() == 1;
    for (auto &target : call.targets) {
      if (!isWithin(assertion.scope, target))
        continue;
      if (call.levels == 0)
        return true;
      // Count the instances between the target and the assertion.
      unsigned depth = 0;
      for (int i = assertion.occurrence; i >= 0; i = occurrences[i].parent) {
        auto &path = occurrences[i].path;
        if (path.size() <= target.size() || !isWithin(path, target))
          break;
        ++depth;
      }
      if (depth < call.levels)
        return true;
    }
    return false;
  }

  LogicalResult run();
};
} // namespace

LogicalResult Analysis::run() {
  auto &root = context.compilation.getRoot();

  // Scan the hierarchy. Most designs have no assertion control: stop there.
  for (auto *inst : root.topInstances) {
    if (getCanonicalBody(*inst)->getDefinition().definitionKind ==
        slang::ast::DefinitionKind::Interface)
      continue;
    roots.push_back(occurrences.size());
    walk(*inst, -1, inst->getHierarchicalPath());
  }
  BodyScan packages;
  for (auto *package : context.compilation.getPackages()) {
    Scanner scanner(packages);
    package->visit(scanner);
  }
  for (auto *unit : root.compilationUnits) {
    Scanner scanner(packages);
    for (auto &member : unit->members())
      if (!member.as_if<slang::ast::InstanceSymbol>())
        member.visit(scanner);
  }
  bool hasCalls = packages.hasCalls;
  for (auto &[body, scan] : scans)
    hasCalls |= scan.hasCalls;
  if (!hasCalls)
    return success();
  for (auto &item : packages.items) {
    ItemOccurrence entry;
    entry.item = item;
    entry.occurrence = -1;
    entry.scope = item.scope ? item.scope->getHierarchicalPath() : "";
    items.push_back(std::move(entry));
  }

  // Which calls control each assertion: assertions controlled by the same
  // calls form a class.
  SmallVector<unsigned> calls, assertions;
  for (auto [i, entry] : llvm::enumerate(items)) {
    if (entry.item.call) {
      if (failed(resolveCall(entry)))
        return failure();
      calls.push_back(i);
    } else {
      assertions.push_back(i);
    }
  }
  std::map<SmallVector<unsigned>, unsigned> classIds;
  for (auto a : assertions) {
    SmallVector<unsigned> controllers;
    for (auto c : calls)
      if (controls(items[c], items[a]))
        controllers.push_back(c);
    if (controllers.empty())
      continue;
    auto [it, inserted] = classIds.try_emplace(controllers, classIds.size());
    items[a].cls = it->second;
    for (auto c : controllers)
      items[c].classes.push_back(it->second);
  }
  for (auto c : calls) {
    auto &classes = items[c].classes;
    llvm::sort(classes);
    classes.erase(std::unique(classes.begin(), classes.end()), classes.end());
  }
  context.assertionFlags.resize(classIds.size());

  // Specialize the module bodies, children first: a body's lowering depends
  // on the classes of its own assertions and calls and on the lowerings of
  // its sub-instances.
  auto &specs = context.assertionControlSpecs;
  specs.clear();
  specs.emplace_back();
  std::map<std::vector<uint64_t>, unsigned> specIds;
  for (auto &occ : llvm::reverse(occurrences)) {
    std::vector<uint64_t> key{reinterpret_cast<uintptr_t>(occ.body)};
    for (auto i : occ.items) {
      auto &entry = items[i];
      if (entry.item.inSubroutine)
        continue;
      key.push_back(entry.cls + 1);
      key.push_back(entry.classes.size());
      key.insert(key.end(), entry.classes.begin(), entry.classes.end());
    }
    for (auto &[inst, child] : occ.children)
      key.push_back(occurrences[child].spec);
    auto [it, inserted] = specIds.try_emplace(std::move(key), specs.size());
    occ.spec = it->second;
    if (!inserted)
      continue;
    auto &spec = specs.emplace_back();
    for (auto i : occ.items) {
      auto &entry = items[i];
      if (entry.item.inSubroutine)
        continue;
      // An interface's statements are lowered in the module that expands
      // it; a body that expands one interface body twice, differently
      // controlled, cannot be lowered.
      if (entry.item.call) {
        auto [it, inserted] =
            spec.sets.try_emplace(entry.item.call, entry.classes);
        if (!inserted && it->second != entry.classes)
          return mlir::emitError(
                     context.convertLocation(entry.item.call->sourceRange))
                 << "unsupported: assertion control call of an interface "
                    "instantiated twice in a module, controlling different "
                    "assertions";
      } else if (entry.cls >= 0) {
        auto [it, inserted] =
            spec.gates.try_emplace(entry.item.assertion, entry.cls);
        if (!inserted && it->second != unsigned(entry.cls))
          return mlir::emitError(
                     context.convertLocation(entry.item.assertion->sourceRange))
                 << "unsupported: assertion of an interface instantiated "
                    "twice in a module, controlled by different calls";
      }
    }
    for (auto &[inst, child] : occ.children)
      spec.children[inst] = occurrences[child].spec;
  }
  for (auto r : roots)
    context.assertionControlTops[occurrences[r].inst] = occurrences[r].spec;

  // Functions, tasks and packages are lowered once: their assertions and
  // calls must have one class in every instance.
  for (auto &entry : items) {
    if (entry.occurrence >= 0 && !entry.item.inSubroutine)
      continue;
    if (entry.item.call) {
      auto [it, inserted] = context.sharedAssertionSets.try_emplace(
          entry.item.call, entry.classes);
      if (!inserted && it->second && *it->second != entry.classes)
        it->second = std::nullopt;
    } else {
      unsigned value = entry.cls + 1;
      auto [it, inserted] =
          context.sharedAssertionGates.try_emplace(entry.item.assertion, value);
      if (!inserted && it->second && *it->second != value)
        it->second = std::nullopt;
    }
  }
  return success();
}

LogicalResult Context::analyzeAssertionControl() {
  return Analysis(*this).run();
}

unsigned Context::getInstanceSpec(const slang::ast::InstanceSymbol &inst) {
  if (assertionControlSpecs.empty())
    return 0;
  return assertionControlSpecs[currentAssertionSpec].children.lookup(&inst);
}

/// The flag of class `cls`, created on first use: a two-valued bit, initially
/// set.
static moore::GlobalVariableOp getAssertionFlag(Context &context,
                                                unsigned cls) {
  auto &flag = context.assertionFlags[cls];
  if (flag)
    return flag;
  OpBuilder::InsertionGuard guard(context.builder);
  context.builder.setInsertionPointToStart(context.intoModuleOp.getBody());
  auto loc = context.intoModuleOp.getLoc();
  auto i1 = moore::IntType::getInt(context.getContext(), 1);
  flag = moore::GlobalVariableOp::create(
      context.builder, loc, ("__assertion_control_" + Twine(cls)).str(),
      /*sym_visibility=*/{}, i1);
  context.builder.setInsertionPointToStart(
      &flag.getInitRegion().emplaceBlock());
  auto on = moore::ConstantOp::create(context.builder, loc,
                                      moore::Domain::TwoValued, true);
  moore::YieldOp::create(context.builder, loc, on);
  context.symbolTable.insert(flag);
  return flag;
}

FailureOr<Value> Context::getAssertionEnable(const slang::ast::Statement &stmt,
                                             Location loc) {
  if (assertionControlSpecs.empty())
    return Value{};
  unsigned cls;
  auto &gates = assertionControlSpecs[currentAssertionSpec].gates;
  if (auto it = gates.find(&stmt); it != gates.end()) {
    cls = it->second;
  } else {
    auto shared = sharedAssertionGates.find(&stmt);
    if (shared == sharedAssertionGates.end())
      return Value{};
    if (!shared->second)
      return mlir::emitError(loc)
             << "unsupported: assertion in a function or task controlled "
                "differently in different instances of its module";
    if (*shared->second == 0)
      return Value{};
    cls = *shared->second - 1;
  }
  auto flag = getAssertionFlag(*this, cls);
  Value ref = moore::GetGlobalVariableOp::create(builder, loc, flag);
  return Value(moore::ReadOp::create(builder, loc, ref));
}

LogicalResult
Context::convertAssertionControl(const slang::ast::CallExpression &call,
                                 Location loc) {
  if (assertionControlSpecs.empty())
    return success();
  ArrayRef<unsigned> classes;
  auto &sets = assertionControlSpecs[currentAssertionSpec].sets;
  if (auto it = sets.find(&call); it != sets.end()) {
    classes = it->second;
  } else {
    auto shared = sharedAssertionSets.find(&call);
    if (shared == sharedAssertionSets.end())
      return success();
    if (!shared->second)
      return mlir::emitError(loc)
             << "unsupported: `" << StringRef(call.getSubroutineName())
             << "` in a function or task controls different assertions in "
                "different instances of its module";
    classes = *shared->second;
  }
  bool on = *getAssertionControl(call) == ksn::AssertOn;
  for (auto cls : classes) {
    auto flag = getAssertionFlag(*this, cls);
    auto ref = moore::GetGlobalVariableOp::create(builder, loc, flag);
    auto value =
        moore::ConstantOp::create(builder, loc, moore::Domain::TwoValued, on);
    moore::BlockingAssignOp::create(builder, loc, ref, value);
  }
  return success();
}
