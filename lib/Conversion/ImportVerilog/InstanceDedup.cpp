//===- InstanceDedup.cpp - Share bodies that differ in message parameters -===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Slang elaborates an instance body per set of parameter values. A parameter
// that only names an instance in its messages (an instance ID string, a bank
// number in a trace) thus gives every instance its own body, which the import
// converts, and the passes after it lower, once per instance. This analysis
// groups the bodies of a module that only differ in the values of such
// parameters, so that one body per group is converted. The parameter values
// the messages read become input ports of the group's module, named
// `dedup_const_<parameter>`, and every instance passes its own; a child's
// ports whose values differ between the bodies of a group are forwarded the
// same way (`dedup_const_<instance>_<parameter>`).
//
// A parameter is shared by a group if every reference to it in the source of
// the module is one of these:
// - a value in the arguments of a display, write or severity task in the
//   module's own processes (not in a function or task), reached through
//   operators the import converts to operations and never folds;
// - in the value of another parameter of the module, whose value is compared
//   unless it is shared itself;
// - in a parameter assignment of an instance of a module or an interface,
//   whose body is compared;
// - in a generate block that is not instantiated.
// The references are found in the syntax tree of the module, so that none is
// missed (a generate condition, a type, a function); the ones in messages and
// instances are confirmed on the elaborated body of the first member of each
// group.
//
// Two bodies are in the same group if they are of the same module, give its
// other parameters equal values and these equal types, have child instances
// of the same groups in the same order and the same interface connections,
// and neither has hierarchical references, bind directives or configuration
// rules. They then elaborate to the same members, except for the values that
// messages read. Anything else keeps the body to itself; hw-dedup, after the
// lowering, still merges the modules that turn out equivalent.
//
//===----------------------------------------------------------------------===//

#include "ImportVerilogInternals.h"
#include "slang/ast/InstanceCacheKey.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"

using namespace circt;
using namespace ImportVerilog;

namespace ast = slang::ast;
namespace syn = slang::syntax;
using slang::parsing::KnownSystemName;
using syn::SyntaxKind;

static StringRef toStringRef(std::string_view s) {
  return StringRef(s.data(), s.size());
}

//===----------------------------------------------------------------------===//
// References in the Source of a Module
//===----------------------------------------------------------------------===//

namespace {
/// A reference to a parameter that only the elaborated body can tell is
/// harmless.
struct NameRef {
  enum Kind {
    /// In a parameter assignment of an instantiation (`node`).
    InstanceParam,
    /// Anywhere else; harmless if a message reads it.
    Other
  };
  Kind kind;
  /// The instantiation, or the name itself.
  const syn::SyntaxNode *node;
  /// The name.
  const syn::SyntaxNode *name;
};

/// What the source of a module says about its parameters.
struct ModuleRefs {
  /// The value parameters, by index in the definition, whose references may
  /// all be harmless.
  llvm::BitVector candidates;
  /// The references to each candidate to confirm on an elaborated body.
  SmallVector<SmallVector<NameRef, 2>, 0> refs;
  /// Whether the module declares something that affects other bodies (a bind
  /// directive, an interface method).
  bool hasSideEffects = false;
};

/// Find the references to the value parameters of a module in its source.
struct NameScanner : public syn::SyntaxVisitor<NameScanner> {
  NameScanner(const syn::SyntaxNode &root, ModuleRefs &info,
              const llvm::StringMap<unsigned> &index,
              const DenseSet<const syn::SyntaxNode *> &initializers)
      : root(root), info(info), index(index), initializers(initializers) {}

  void handle(const syn::IdentifierNameSyntax &name) {
    auto it = index.find(toStringRef(name.identifier.valueText()));
    if (it == index.end() || !info.candidates.test(it->second))
      return;
    classify(name, it->second);
  }

  // `P[i]` and `P[i][j +: w]`.
  void handle(const syn::IdentifierSelectNameSyntax &name) {
    auto it = index.find(toStringRef(name.identifier.valueText()));
    if (it != index.end() && info.candidates.test(it->second))
      classify(name, it->second);
    visitDefault(name);
  }

  // `.P` connects what `P` names to a port of the same name, and `.*` may.
  void handle(const syn::NamedPortConnectionSyntax &conn) {
    if (!conn.openParen) {
      auto it = index.find(toStringRef(conn.name.valueText()));
      if (it != index.end())
        info.candidates.reset(it->second);
    }
    visitDefault(conn);
  }
  void handle(const syn::WildcardPortConnectionSyntax &) {
    info.candidates.reset();
  }

  void handle(const syn::BindDirectiveSyntax &) { info.hasSideEffects = true; }

  void handle(const syn::FunctionPrototypeSyntax &proto) {
    // An interface method defined in a module (`task bus.method`).
    if (proto.name && proto.name->kind == SyntaxKind::ScopedName)
      info.hasSideEffects = true;
    visitDefault(proto);
  }

  void classify(const syn::NameSyntax &name, unsigned param) {
    const syn::SyntaxNode *node = &name;
    // `x.P` and `p::P` name something else.
    if (auto *parent = node->parent.get();
        parent && parent->kind == SyntaxKind::ScopedName &&
        parent->as<syn::ScopedNameSyntax>().right == node) {
      info.candidates.reset(param);
      return;
    }
    for (auto *parent = node->parent.get(); parent;
         parent = parent->parent.get()) {
      // In the value of a parameter of the module: that value is compared.
      if (initializers.contains(parent))
        return;
      if (parent->kind == SyntaxKind::ParameterValueAssignment) {
        auto *inst = parent->parent.get();
        if (inst && inst->kind == SyntaxKind::HierarchyInstantiation) {
          info.refs[param].push_back({NameRef::InstanceParam, inst, &name});
          return;
        }
      }
      if (parent == &root)
        break;
      // A nested module.
      if (parent->kind == SyntaxKind::ModuleDeclaration ||
          parent->kind == SyntaxKind::InterfaceDeclaration ||
          parent->kind == SyntaxKind::ProgramDeclaration) {
        info.candidates.reset(param);
        return;
      }
    }
    info.refs[param].push_back({NameRef::Other, &name, &name});
  }

  const syn::SyntaxNode &root;
  ModuleRefs &info;
  const llvm::StringMap<unsigned> &index;
  const DenseSet<const syn::SyntaxNode *> &initializers;
};
} // namespace

//===----------------------------------------------------------------------===//
// Messages of an Elaborated Body
//===----------------------------------------------------------------------===//

namespace {
/// Find the references to parameters of a body that only messages read, the
/// instantiations, and the generate blocks that are not instantiated.
struct BodyScanner
    : public ast::ASTVisitor<BodyScanner, ast::VisitFlags::Statements> {
  explicit BodyScanner(const ast::InstanceBodySymbol &body) : body(body) {}

  // Instances: their bodies are compared, not scanned.
  void handle(const ast::InstanceSymbol &inst) {
    if (auto *syntax = inst.getSyntax())
      if (auto *parent = syntax->parent.get();
          parent && parent->kind == SyntaxKind::HierarchyInstantiation)
        instantiations.insert(parent);
  }

  // Functions and tasks are converted on their own, without the module's
  // ports in scope; classes and the like are left alone.
  void handle(const ast::SubroutineSymbol &) {}
  void handle(const ast::MethodPrototypeSymbol &) {}
  void handle(const ast::ClassType &) {}
  void handle(const ast::GenericClassDefSymbol &) {}
  void handle(const ast::CovergroupType &) {}
  void handle(const ast::CheckerInstanceSymbol &) {}

  // Which values a message in a process can read from a port depends on how
  // the process is lowered. A clocked process, or one that runs once, reads
  // them like constants. A combinational process only stays one if it
  // observes every value it reads from outside: the lowering of
  // `always_comb` and `always_latch` observes integers, but not strings, and
  // a process with another sensitivity list observes neither.
  void handle(const ast::ProceduralBlockSymbol &block) {
    using ast::ProceduralBlockKind;
    switch (block.procedureKind) {
    case ProceduralBlockKind::Initial:
    case ProceduralBlockKind::Final:
    case ProceduralBlockKind::AlwaysFF:
      readable = Readable::Any;
      break;
    case ProceduralBlockKind::AlwaysComb:
    case ProceduralBlockKind::AlwaysLatch:
      readable = Readable::Integers;
      break;
    case ProceduralBlockKind::Always:
      readable = isClocked(block.getBody()) ? Readable::Any : Readable::None;
      break;
    }
    visitDefault(block);
    readable = Readable::None;
  }

  /// Whether a statement waits for edges of signals and nothing else.
  static bool isClocked(const ast::Statement &stmt) {
    const auto *timed = stmt.as_if<ast::TimedStatement>();
    if (!timed)
      return false;
    auto isEdge = [](const ast::TimingControl &timing) {
      const auto *event = timing.as_if<ast::SignalEventControl>();
      return event && event->edge != ast::EdgeKind::None;
    };
    if (const auto *list = timed->timing.as_if<ast::EventListControl>())
      return !list->events.empty() &&
             llvm::all_of(list->events,
                          [&](const auto *event) { return isEdge(*event); });
    return isEdge(timed->timing);
  }

  void handle(const ast::GenerateBlockSymbol &block) {
    if (block.isUninstantiated) {
      if (auto *syntax = block.getSyntax())
        uninstantiated.insert(syntax);
      return;
    }
    visitDefault(block);
  }

  void handle(const ast::ExpressionStatement &stmt) {
    auto *call = stmt.expr.as_if<ast::CallExpression>();
    if (readable == Readable::None || !call || !call->isSystemCall())
      return;
    auto args = call->arguments();
    switch (call->getKnownSystemName()) {
    case KnownSystemName::Display:
    case KnownSystemName::DisplayB:
    case KnownSystemName::DisplayO:
    case KnownSystemName::DisplayH:
    case KnownSystemName::Write:
    case KnownSystemName::WriteB:
    case KnownSystemName::WriteO:
    case KnownSystemName::WriteH:
    case KnownSystemName::Info:
    case KnownSystemName::Warning:
    case KnownSystemName::Error:
      break;
    // Not the file descriptor, nor the finish number.
    case KnownSystemName::FDisplay:
    case KnownSystemName::FDisplayB:
    case KnownSystemName::FDisplayO:
    case KnownSystemName::FDisplayH:
    case KnownSystemName::FWrite:
    case KnownSystemName::FWriteB:
    case KnownSystemName::FWriteO:
    case KnownSystemName::FWriteH:
    case KnownSystemName::Fatal:
      if (args.empty())
        return;
      args = args.subspan(1);
      break;
    default:
      return;
    }
    for (auto *arg : args)
      visitValue(*arg, /*direct=*/true);
  }

  /// Visit an expression whose value a message prints. `direct` if it is an
  /// argument itself: a string is only read there, where the import formats
  /// it as a value whether or not it is a constant. `name` is the syntax of
  /// a name with selects (`P[i]`) the expression is the name of.
  void visitValue(const ast::Expression &expr, bool direct,
                  const syn::SyntaxNode *name = nullptr) {
    using ast::ExpressionKind;
    // The selects of a name with selects share its syntax, or have none.
    auto selected = [&]() -> const syn::SyntaxNode * {
      const auto *syntax = expr.syntax ? expr.syntax : name;
      return syntax && syntax->kind == SyntaxKind::IdentifierSelectName
                 ? syntax
                 : nullptr;
    };
    switch (expr.kind) {
    case ExpressionKind::NamedValue: {
      auto *param = expr.as<ast::NamedValueExpression>()
                        .symbol.as_if<ast::ParameterSymbol>();
      const auto *syntax = expr.syntax ? expr.syntax : name;
      if (!param || !syntax ||
          param->getParentScope() != static_cast<const ast::Scope *>(&body))
        return;
      const auto &type = param->getType();
      if (type.isString() ? !direct || readable != Readable::Any
                          : !type.isIntegral())
        return;
      reads.insert(syntax);
      readParams.insert(param);
      return;
    }
    case ExpressionKind::Conversion:
      return visitValue(expr.as<ast::ConversionExpression>().operand(), false);
    case ExpressionKind::UnaryOp:
      return visitValue(expr.as<ast::UnaryExpression>().operand(), false);
    case ExpressionKind::BinaryOp: {
      const auto &binary = expr.as<ast::BinaryExpression>();
      visitValue(binary.left(), false);
      return visitValue(binary.right(), false);
    }
    case ExpressionKind::ConditionalOp: {
      const auto &cond = expr.as<ast::ConditionalExpression>();
      for (const auto &c : cond.conditions)
        if (!c.pattern)
          visitValue(*c.expr, false);
      visitValue(cond.left(), false);
      return visitValue(cond.right(), false);
    }
    case ExpressionKind::Concatenation:
      for (const auto *operand :
           expr.as<ast::ConcatenationExpression>().operands())
        visitValue(*operand, false);
      return;
    case ExpressionKind::Replication:
      return visitValue(expr.as<ast::ReplicationExpression>().concat(), false);
    case ExpressionKind::ElementSelect:
      return visitValue(expr.as<ast::ElementSelectExpression>().value(), false,
                        selected());
    case ExpressionKind::RangeSelect:
      return visitValue(expr.as<ast::RangeSelectExpression>().value(), false,
                        selected());
    case ExpressionKind::MemberAccess:
      return visitValue(expr.as<ast::MemberAccessExpression>().value(), false);
    case ExpressionKind::Call: {
      const auto &call = expr.as<ast::CallExpression>();
      if (!call.isSystemCall())
        return;
      auto args = call.arguments();
      switch (call.getKnownSystemName()) {
      case KnownSystemName::SFormatF:
        // Not the format, which slang would parse for specifiers if it were a
        // constant.
        for (const auto *arg : args.subspan(args.empty() ? 0 : 1))
          visitValue(*arg, true);
        return;
      case KnownSystemName::Signed:
      case KnownSystemName::Unsigned:
        for (const auto *arg : args)
          visitValue(*arg, false);
        return;
      default:
        return;
      }
    }
    default:
      return;
    }
  }

  const ast::InstanceBodySymbol &body;
  /// What the messages of the process being scanned can read from ports.
  enum class Readable { None, Integers, Any } readable = Readable::None;
  /// The names of the parameter references that only messages read.
  DenseSet<const syn::SyntaxNode *> reads;
  DenseSet<const ast::ParameterSymbol *> readParams;
  /// The instantiations of modules, programs and interfaces.
  DenseSet<const syn::SyntaxNode *> instantiations;
  /// The syntax of the generate blocks that are not instantiated.
  DenseSet<const syn::SyntaxNode *> uninstantiated;
};
} // namespace

//===----------------------------------------------------------------------===//
// Grouping
//===----------------------------------------------------------------------===//

namespace {
class InstanceDedup {
public:
  explicit InstanceDedup(Context &context) : context(context) {}
  void run();

private:
  struct Body {
    unsigned group = 0;
    /// The module, program and interface instances, in member order.
    SmallVector<const ast::InstanceSymbol *> children;
    /// The value of each port of the group's module.
    SmallVector<slang::ConstantValue> slotValues;
  };

  struct Group {
    const ast::InstanceBodySymbol *rep;
    const ModuleRefs *refs = nullptr;
    bool verified = false;
    /// The parameters whose values may differ between the members.
    llvm::BitVector shared;
    DenseSet<const ast::ParameterSymbol *> readParams;
    SmallVector<const ast::InstanceBodySymbol *> members;
    unsigned contextGroup = ~0u;
  };

  /// Bodies equal up to the values of the candidate parameters.
  struct Proto {
    const ast::InstanceBodySymbol *first;
    SmallVector<uint64_t> key;
    SmallVector<unsigned> groups;
  };

  unsigned visit(const ast::InstanceBodySymbol &body);
  unsigned assign(const ast::InstanceBodySymbol &body, ArrayRef<uint64_t> key);
  unsigned newGroup(const ast::InstanceBodySymbol &body, const ModuleRefs *refs,
                    bool verified);
  void collectChildren(const ast::Scope &scope,
                       SmallVectorImpl<const ast::InstanceSymbol *> &children);
  uint64_t interfaceKey(const ast::Symbol *connection,
                        const ast::ModportSymbol *modport);
  bool isExcluded(const ast::InstanceBodySymbol &body) const;
  const ModuleRefs &getModuleRefs(const ast::DefinitionSymbol &def);
  void verify(Group &group);
  bool sameParams(const ast::InstanceBodySymbol &a,
                  const ast::InstanceBodySymbol &b,
                  const llvm::BitVector &candidates) const;
  void finalize(Group &group);
  std::string childName(const ast::InstanceSymbol &inst,
                        const ast::InstanceBodySymbol &body) const;

  Context &context;
  DenseMap<const ast::InstanceBodySymbol *, Body> bodies;
  DenseMap<const ast::DefinitionSymbol *, std::unique_ptr<ModuleRefs>> modules;
  /// The parameter names hierarchical references name, by module.
  DenseMap<const ast::DefinitionSymbol *, llvm::StringSet<>> hierNames;
  std::vector<Group> groups;
  std::vector<Proto> protos;
  DenseMap<size_t, SmallVector<unsigned, 1>> protoIndex;
  llvm::StringMap<unsigned> interfaceKeys;
  DenseSet<StringRef> blackboxes;
};
} // namespace

static const ast::InstanceBodySymbol &
canonicalBody(const ast::InstanceSymbol &inst) {
  return *getCanonicalBody(inst);
}

void InstanceDedup::run() {
  for (auto &name : context.options.blackboxModules)
    blackboxes.insert(name);
  for (auto *target : context.dedupHierTargets)
    if (target->kind == ast::SymbolKind::Parameter)
      if (auto *scope = target->getParentScope())
        if (auto *body = scope->getContainingInstance())
          hierNames[&body->getDefinition()].insert(toStringRef(target->name));

  for (auto *inst : context.compilation.getRoot().topInstances)
    visit(canonicalBody(*inst));

  // Groups are created after the groups of their children.
  for (auto &group : groups)
    if (group.members.size() > 1)
      finalize(group);
}

/// Collect the module, program and interface instances of a scope, in the
/// order of its members.
void InstanceDedup::collectChildren(
    const ast::Scope &scope,
    SmallVectorImpl<const ast::InstanceSymbol *> &children) {
  for (const auto &member : scope.members()) {
    switch (member.kind) {
    case ast::SymbolKind::Instance:
      children.push_back(&member.as<ast::InstanceSymbol>());
      break;
    case ast::SymbolKind::InstanceArray:
      collectChildren(member.as<ast::InstanceArraySymbol>(), children);
      break;
    case ast::SymbolKind::GenerateBlock:
      if (!member.as<ast::GenerateBlockSymbol>().isUninstantiated)
        collectChildren(member.as<ast::GenerateBlockSymbol>(), children);
      break;
    case ast::SymbolKind::GenerateBlockArray:
      for (const auto *entry :
           member.as<ast::GenerateBlockArraySymbol>().entries)
        if (!entry->isUninstantiated)
          collectChildren(*entry, children);
      break;
    default:
      break;
    }
  }
}

/// A key for the interface instance (or array) a port connects to: equal keys
/// give the same signals.
uint64_t InstanceDedup::interfaceKey(const ast::Symbol *connection,
                                     const ast::ModportSymbol *modport) {
  std::string key;
  llvm::raw_string_ostream os(key);
  while (connection && connection->kind == ast::SymbolKind::InstanceArray) {
    const auto &array = connection->as<ast::InstanceArraySymbol>();
    os << '[' << array.range.left << ':' << array.range.right << ']';
    connection = array.elements.empty() ? nullptr : array.elements[0];
  }
  if (const auto *inst =
          connection ? connection->as_if<ast::InstanceSymbol>() : nullptr) {
    const auto &body = inst->body;
    os << &body.getDefinition();
    for (const auto *param : body.getParameters()) {
      if (const auto *value = param->symbol.as_if<ast::ParameterSymbol>())
        os << ';' << value->getValue().toString();
      else
        os << ';'
           << param->symbol.as<ast::TypeParameterSymbol>()
                  .targetType.getType()
                  .toString();
    }
  } else {
    os << "?";
  }
  if (modport)
    os << '.' << toStringRef(modport->name);
  auto [it, inserted] = interfaceKeys.try_emplace(key, interfaceKeys.size());
  return (uint64_t(1) << 63) | it->second;
}

bool InstanceDedup::isExcluded(const ast::InstanceBodySymbol &body) const {
  if (body.flags.has(ast::InstanceFlags::TargetedByBind) ||
      !body.parentInstance ||
      !ast::InstanceCacheKey::isEligibleForCaching(*body.parentInstance))
    return true;
  const auto &def = body.getDefinition();
  if (def.definitionKind != ast::DefinitionKind::Module &&
      def.definitionKind != ast::DefinitionKind::Program)
    return true;
  if (blackboxes.contains(toStringRef(def.name)))
    return true;
  if (context.dedupHierBodies.contains(&body))
    return true;
  auto it = context.hierPaths.find(&body);
  return it != context.hierPaths.end() && !it->second.empty();
}

const ModuleRefs &
InstanceDedup::getModuleRefs(const ast::DefinitionSymbol &def) {
  auto &slot = modules[&def];
  if (slot)
    return *slot;
  slot = std::make_unique<ModuleRefs>();
  auto &info = *slot;
  info.candidates.resize(def.parameters.size());
  info.refs.resize(def.parameters.size());

  const auto *hier = hierNames.count(&def) ? &hierNames[&def] : nullptr;
  llvm::StringMap<unsigned> index;
  DenseSet<const syn::SyntaxNode *> initializers;
  for (auto [i, param] : llvm::enumerate(def.parameters)) {
    if (!param.hasSyntax || param.isTypeParam)
      continue;
    if (param.valueDecl && param.valueDecl->initializer)
      initializers.insert(param.valueDecl->initializer);
    auto name = toStringRef(param.name);
    // A name declared twice is not tracked.
    if (!index.try_emplace(name, i).second) {
      info.candidates.reset(index[name]);
      continue;
    }
    if (!hier || !hier->contains(name))
      info.candidates.set(i);
  }
  if (const auto *root = def.getSyntax()) {
    NameScanner scanner(*root, info, index, initializers);
    root->visit(scanner);
  } else {
    info.candidates.reset();
  }
  return info;
}

/// Whether two bodies of a module give its parameters equal values, but for
/// `candidates`, which only need equal types.
bool InstanceDedup::sameParams(const ast::InstanceBodySymbol &a,
                               const ast::InstanceBodySymbol &b,
                               const llvm::BitVector &candidates) const {
  auto lparams = a.getParameters();
  auto rparams = b.getParameters();
  if (lparams.size() != rparams.size())
    return false;
  for (size_t i = 0; i < lparams.size(); ++i) {
    const auto &l = lparams[i]->symbol;
    const auto &r = rparams[i]->symbol;
    if (l.kind != r.kind)
      return false;
    if (const auto *lp = l.as_if<ast::ParameterSymbol>()) {
      const auto &rp = r.as<ast::ParameterSymbol>();
      if (!lp->getType().isMatching(rp.getType()))
        return false;
      if ((i >= candidates.size() || !candidates.test(i)) &&
          lp->getValue() != rp.getValue())
        return false;
    } else {
      const auto &lt = l.as<ast::TypeParameterSymbol>().targetType.getType();
      const auto &rt = r.as<ast::TypeParameterSymbol>().targetType.getType();
      if (!lt.isMatching(rt) && !lt.isIdenticalStructUnion(rt))
        return false;
    }
  }
  return true;
}

unsigned InstanceDedup::newGroup(const ast::InstanceBodySymbol &body,
                                 const ModuleRefs *refs, bool verified) {
  groups.push_back({});
  auto &group = groups.back();
  group.rep = &body;
  group.refs = refs;
  group.verified = verified;
  group.members.push_back(&body);
  return groups.size() - 1;
}

unsigned InstanceDedup::visit(const ast::InstanceBodySymbol &body) {
  if (auto it = bodies.find(&body); it != bodies.end())
    return it->second.group;

  SmallVector<const ast::InstanceSymbol *> children;
  collectChildren(body, children);

  // The key: the groups of the child modules, the interfaces of the child
  // interfaces and of the interface ports.
  SmallVector<uint64_t> key;
  for (const auto *child : children) {
    const auto &childBody = canonicalBody(*child);
    if (childBody.getDefinition().definitionKind ==
        ast::DefinitionKind::Interface)
      key.push_back(interfaceKey(child, nullptr));
    else
      key.push_back(visit(childBody));
  }
  for (const auto *port : body.getPortList())
    if (const auto *iface = port->as_if<ast::InterfacePortSymbol>()) {
      auto [connection, modport] = iface->getConnection();
      key.push_back(interfaceKey(connection, modport));
    }

  unsigned group = assign(body, key);
  auto &entry = bodies[&body];
  entry.group = group;
  entry.children = std::move(children);
  return group;
}

unsigned InstanceDedup::assign(const ast::InstanceBodySymbol &body,
                               ArrayRef<uint64_t> key) {
  if (isExcluded(body)) {
    LLVM_DEBUG({
      llvm::dbgs() << "dedup: " << toStringRef(body.name) << ": excluded"
                   << (context.dedupHierBodies.contains(&body) ? " (hier ref)"
                                                               : "");
      auto it = context.hierPaths.find(&body);
      if (it != context.hierPaths.end() && !it->second.empty())
        llvm::dbgs() << " (hier path " << it->second.front().hierName << ")";
      llvm::dbgs() << "\n";
    });
    return newGroup(body, nullptr, true);
  }
  const auto &def = body.getDefinition();
  const auto &refs = getModuleRefs(def);
  // A module without candidates is left to slang, which shares the bodies it
  // can.
  if (refs.hasSideEffects || refs.candidates.none())
    return newGroup(body, nullptr, true);

  size_t hash = llvm::hash_combine(
      &def, llvm::hash_combine_range(key.begin(), key.end()));
  for (auto [i, param] : llvm::enumerate(body.getParameters())) {
    if (const auto *value = param->symbol.as_if<ast::ParameterSymbol>()) {
      hash = llvm::hash_combine(hash, value->getType().hash());
      if (!refs.candidates.test(i))
        hash = llvm::hash_combine(hash, value->getValue().hash());
    } else {
      hash =
          llvm::hash_combine(hash, param->symbol.as<ast::TypeParameterSymbol>()
                                       .targetType.getType()
                                       .hash());
    }
  }

  // Find the bodies equal up to the candidates.
  Proto *proto = nullptr;
  auto &bucket = protoIndex[hash];
  for (unsigned index : bucket) {
    auto &other = protos[index];
    if (&other.first->getDefinition() == &def &&
        ArrayRef<uint64_t>(other.key) == key &&
        sameParams(body, *other.first, refs.candidates)) {
      proto = &other;
      break;
    }
  }
  if (!proto) {
    bucket.push_back(protos.size());
    protos.push_back({&body, SmallVector<uint64_t>(key), {}});
    unsigned group = newGroup(body, &refs, false);
    protos.back().groups.push_back(group);
    return group;
  }

  // Join the first group whose members give the parameters it does not share
  // the same values. A group is only verified once a second body could join.
  for (unsigned index : proto->groups) {
    auto &group = groups[index];
    if (!group.verified)
      verify(group);
    if (!sameParams(body, *group.rep, group.shared))
      continue;
    group.members.push_back(&body);
    return index;
  }
  unsigned group = newGroup(body, &refs, false);
  proto->groups.push_back(group);
  return group;
}

/// Find the candidates the elaborated body of a group's first member confirms.
void InstanceDedup::verify(Group &group) {
  group.verified = true;
  const auto &refs = *group.refs;
  BodyScanner scanner(*group.rep);
  scanner.visit(*group.rep);

  auto isUninstantiated = [&](const syn::SyntaxNode *node) {
    if (scanner.uninstantiated.empty())
      return false;
    for (; node; node = node->parent.get())
      if (scanner.uninstantiated.contains(node))
        return true;
    return false;
  };

  // The expression of a reference in parentheses is the parenthesized one.
  auto isRead = [&](const syn::SyntaxNode *node) {
    for (; node; node = node->parent.get()) {
      if (scanner.reads.contains(node))
        return true;
      auto *parent = node->parent.get();
      if (!parent || parent->kind != SyntaxKind::ParenthesizedExpression)
        return false;
    }
    return false;
  };

  group.shared = refs.candidates;
  for (unsigned i : refs.candidates.set_bits()) {
    for (const auto &ref : refs.refs[i]) {
      bool harmless = ref.kind == NameRef::InstanceParam
                          ? scanner.instantiations.contains(ref.node)
                          : isRead(ref.node);
      if (!harmless && !isUninstantiated(ref.name)) {
        LLVM_DEBUG(llvm::dbgs()
                   << "dedup: " << toStringRef(group.rep->name) << ": `"
                   << toStringRef(group.rep->getDefinition().parameters[i].name)
                   << "` not shared: "
                   << (ref.kind == NameRef::InstanceParam ? "instance" : "read")
                   << " reference `" << ref.name->toString() << "` in `"
                   << ref.name->parent->toString() << "`\n");
        group.shared.reset(i);
        break;
      }
    }
  }
  auto params = group.rep->getParameters();
  for (unsigned i : group.shared.set_bits())
    if (const auto *param = params[i]->symbol.as_if<ast::ParameterSymbol>())
      if (scanner.readParams.contains(param))
        group.readParams.insert(param);
}

/// A name for a child instance of a body, relative to the body.
std::string
InstanceDedup::childName(const ast::InstanceSymbol &inst,
                         const ast::InstanceBodySymbol &body) const {
  SmallVector<std::string> parts;
  if (inst.arrayPath.empty()) {
    parts.push_back(std::string(inst.name));
  } else {
    std::string name(inst.getArrayName());
    for (auto index : inst.arrayPath)
      name += "_" + std::to_string(index);
    parts.push_back(name);
  }
  for (const auto *scope = inst.getParentScope();
       scope && scope != static_cast<const ast::Scope *>(&body);) {
    const auto &sym = scope->asSymbol();
    if (const auto *block = sym.as_if<ast::GenerateBlockSymbol>()) {
      std::string name(block->getExternalName());
      for (auto &c : name)
        if (!llvm::isAlnum(c) && c != '_')
          c = '_';
      parts.push_back(name);
    }
    scope = sym.getParentScope();
  }
  std::string result;
  for (auto &part : llvm::reverse(parts)) {
    if (!result.empty())
      result += '_';
    result += part;
  }
  return result;
}

static constexpr StringLiteral slotPrefix = "dedup_const_";

/// Choose the ports of a group's module and each member's values for them.
void InstanceDedup::finalize(Group &group) {
  Context::DedupGroup result;
  result.rep = group.rep;
  llvm::StringSet<> names;
  for (const auto *port : group.rep->getPortList())
    names.insert(toStringRef(port->name));
  auto uniqueName = [&](std::string name) {
    if (names.insert(name).second)
      return name;
    for (unsigned n = 0;; ++n) {
      auto candidate = name + "_" + std::to_string(n);
      if (names.insert(candidate).second)
        return candidate;
    }
  };
  SmallVector<SmallVector<slang::ConstantValue>> values(group.members.size());

  // The parameters messages read whose values differ.
  auto repParams = group.rep->getParameters();
  for (unsigned i : group.shared.set_bits()) {
    const auto *param = repParams[i]->symbol.as_if<ast::ParameterSymbol>();
    if (!param || !group.readParams.contains(param))
      continue;
    bool differs = false;
    for (const auto *member : group.members)
      differs |= member->getParameters()[i]
                     ->symbol.as<ast::ParameterSymbol>()
                     .getValue() != param->getValue();
    if (!differs)
      continue;
    Context::DedupSlot slot;
    slot.name = uniqueName((slotPrefix + toStringRef(param->name)).str());
    slot.type = &param->getType();
    slot.param = param;
    result.slots.push_back(std::move(slot));
    for (auto [m, member] : llvm::enumerate(group.members))
      values[m].push_back(member->getParameters()[i]
                              ->symbol.as<ast::ParameterSymbol>()
                              .getValue());
  }

  // The ports of the child modules whose values differ.
  const auto &repChildren = bodies[group.rep].children;
  for (auto [k, child] : llvm::enumerate(repChildren)) {
    auto childIt = context.dedupMembers.find(&canonicalBody(*child));
    if (childIt == context.dedupMembers.end())
      continue;
    const auto &childGroup = context.dedupGroups[childIt->second.group];
    for (auto [j, childSlot] : llvm::enumerate(childGroup.slots)) {
      bool differs = false;
      SmallVector<const slang::ConstantValue *> memberValues;
      for (const auto *member : group.members) {
        // The bodies of the members' k-th children are in the child's group:
        // it is part of their key.
        const auto *memberChild = bodies[member].children[k];
        auto memberIt = context.dedupMembers.find(&canonicalBody(*memberChild));
        assert(memberIt != context.dedupMembers.end() &&
               memberIt->second.group == childIt->second.group);
        const auto &memberValue = memberIt->second.slotValues[j];
        differs |= memberValue != childIt->second.slotValues[j];
        memberValues.push_back(&memberValue);
      }
      if (!differs)
        continue;
      Context::DedupSlot slot;
      StringRef suffix = childSlot.name;
      suffix.consume_front(slotPrefix);
      slot.name = uniqueName(
          (slotPrefix + childName(*child, *group.rep) + "_" + suffix).str());
      slot.type = childSlot.type;
      slot.child = child;
      slot.childSlot = j;
      result.slots.push_back(std::move(slot));
      for (auto [m, value] : llvm::enumerate(memberValues))
        values[m].push_back(*value);
    }
  }

  group.contextGroup = context.dedupGroups.size();
  context.dedupGroups.push_back(std::move(result));
  for (auto [m, member] : llvm::enumerate(group.members))
    context.dedupMembers[member] = {group.contextGroup, std::move(values[m])};
}

//===----------------------------------------------------------------------===//
// Context
//===----------------------------------------------------------------------===//

void Context::analyzeInstanceDedup() {
  // Debug info describes each parameter of each body.
  if (!options.dedup || options.debugInfo)
    return;
  InstanceDedup(*this).run();
}

void Context::noteHierarchicalReference(
    const slang::ast::InstanceBodySymbol *body,
    const slang::ast::Symbol &target, bool upward) {
  dedupHierTargets.insert(&target);
  if (!upward)
    return;
  LLVM_DEBUG(llvm::dbgs() << "dedup: upward reference to `" << target.name
                          << "` in " << (body ? body->name : "?") << "\n");
  if (body)
    dedupHierBodies.insert(body);
  if (auto *scope = target.getParentScope())
    if (auto *targetBody = scope->getContainingInstance())
      dedupHierBodies.insert(targetBody);
}

LogicalResult
Context::appendDedupSlotValues(const slang::ast::InstanceSymbol &inst,
                               const slang::ast::InstanceBodySymbol *body,
                               SmallVectorImpl<Value> &values, Location loc) {
  auto it = dedupMembers.find(body);
  if (it == dedupMembers.end())
    return success();
  const auto &group = dedupGroups[it->second.group];
  for (auto [j, slot] : llvm::enumerate(group.slots)) {
    // Forwarded from a port of the module being converted, or this body's own
    // value.
    Value value = dedupForwards.lookup({&inst, unsigned(j)});
    if (!value)
      value = materializeConstant(it->second.slotValues[j], *slot.type, loc);
    if (!value)
      return mlir::emitError(loc)
             << "cannot materialize the value of `" << slot.name << "`";
    values.push_back(value);
  }
  return success();
}

bool Context::readsDedupParam(const slang::ast::Expression &expr) const {
  struct Finder : public ast::ASTVisitor<Finder, ast::VisitFlags::Expressions> {
    explicit Finder(const DenseSet<const ast::ValueSymbol *> &params)
        : params(params) {}
    void handle(const ast::NamedValueExpression &expr) {
      found |= params.contains(&expr.symbol);
    }
    const DenseSet<const ast::ValueSymbol *> &params;
    bool found = false;
  };
  Finder finder(dedupParams);
  expr.visit(finder);
  return finder.found;
}
