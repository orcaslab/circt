//===- Activity.cpp - Activity-driven evaluation of models ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Gives every region of a model's logic a flag in the model's state and
// executes a region only when a value it reads changed since its last
// execution (the pass description in ArcPasses.td).
//
// Why it is exact. Call a region clean when executing it now would write to
// every state the value that state holds, produce the values its readers last
// received, and have no side effect. Every region starts dirty (a zeroed
// state). A region sets its flag (clean) before it executes; afterwards it is
// clean unless it wrote a state it reads, a change that clears its flag again.
// A clean region stays clean as long as none of its inputs changes: its ops
// are deterministic, every state it reads is written either by a region that
// clears its flag on a change, or (an input) compared on every evaluation, and
// every state it writes is written by others only with its flag cleared on a
// change. So skipping a clean region changes nothing, and executing the dirty
// ones in a valid order computes what executing all of them would.
//
//===----------------------------------------------------------------------===//

#include "llvm/Support/MemoryBuffer.h"
#include "circt/Dialect/Arc/ArcOps.h"
#include "circt/Dialect/Arc/ArcPasses.h"
#include "circt/Dialect/Comb/CombOps.h"
#include "circt/Dialect/HW/HWOps.h"
#include "circt/Dialect/HW/HWTypes.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "arc-activity"

namespace circt {
namespace arc {
#define GEN_PASS_DEF_ACTIVITYPASS
#include "circt/Dialect/Arc/ArcPasses.h.inc"
} // namespace arc
} // namespace circt

using namespace mlir;
using namespace circt;
using namespace arc;

static constexpr StringLiteral kOnChange = "arc.on_change";

namespace {

struct BlockPart;

/// A run of ops of one block executed together: gated (under its flag) or
/// executed on every evaluation of its block.
struct ActRegion {
  BlockPart *block = nullptr;
  SmallVector<Operation *> ops;
  bool gated = false;
  /// A container (`scf.if` whose body is partitioned on its own).
  bool container = false;
  unsigned id = 0;     // the flag's number (gated)
  unsigned weight = 0; // ops
  unsigned start = 0;  // global position of its first op
  Value flag;          // `!arc.state<i1>`, set when clean; packed: its word
  unsigned bit = 0;    // packed: its bit in `flag` (`!arc.state<i64>`)
  Value counter;       // stats
  scf::IfOp ifOp;      // the gate, once built
};

/// A partitioned block: the model's body or a container's body.
struct BlockPart {
  Block *block = nullptr;
  BlockPart *parent = nullptr;
  Operation *container = nullptr; // the `scf.if` whose body this is
  SmallVector<Operation *> ops;   // executable ops, final order
  SmallVector<ActRegion *> regions;  // final order
};

/// What an op (with its nested ops) reads, writes and depends on.
struct OpInfo {
  unsigned pos = 0; // in its block, original order
  unsigned weight = 1;
  bool effect = false;   // any side effect other than state accesses
  bool unguarded = false; // a side effect not under an on-change guard
  bool pinned = false;   // executes on every evaluation of its block
  bool container = false;
  SmallVector<Value, 4> reads, writes; // states and memories
};

struct ModelActivity;
struct ActivityPass : public arc::impl::ActivityPassBase<ActivityPass> {
  using ActivityPassBase::ActivityPassBase;
  void runOnOperation() override;
  friend struct ModelActivity;
  /// From the profile: per model, the regions (numbered as a build without
  /// the profile numbers its flags) executed at least `hot-rate` times per
  /// cycle.
  llvm::StringMap<DenseSet<unsigned>> hot;
};

/// The work on one model.
struct ModelActivity {
  ModelActivity(ModelOp model, SymbolTable &symbols, ActivityPass &pass)
      : model(model), symbols(symbols), pass(pass) {}
  LogicalResult run();

  ModelOp model;
  SymbolTable &symbols;
  ActivityPass &pass;
  Value storage;
  Block *body = nullptr;
  Operation *declPoint = nullptr; // the first executable op of the body
  Operation *lastAlloc = nullptr; // new states go after it

  std::vector<std::unique_ptr<BlockPart>> parts;
  std::vector<std::unique_ptr<ActRegion>> regionStore;
  DenseMap<Operation *, OpInfo> info;
  DenseMap<Operation *, ActRegion *> regionOf; // top-level op -> its region
  DenseMap<Operation *, unsigned> gpos;     // top-level op -> global position
  DenseMap<Operation *, unsigned> arcWeight;
  SmallPtrSet<Operation *, 32> created; // ops this pass made (not rewritten)
  Value trueVal, falseVal;

  // Analysis.
  bool isDecl(Operation *op);
  bool isFixed(Operation *op);
  unsigned weightOf(Operation *op);
  void analyzeOp(Operation *op, OpInfo &oi);
  void sinkIntoContainer(scf::IfOp ifOp);
  BlockPart *partition(Block *block, BlockPart *parent, Operation *container);
  void numberPositions(BlockPart *part, unsigned &next);
  ActRegion *regionOfOp(Operation *op);
  Operation *topLevelIn(Operation *op, Block *block);

  // Copies of a crossing value's computation.
  int cloneCost(Value v, unsigned use, int budget,
                function_ref<bool(Value, unsigned, unsigned)> writtenBetween);
  void cloneReads(Value v, SmallVectorImpl<Value> &states);
  Value cloneInto(OpBuilder &b, Value v, IRMapping &map);

  // Rewriting.
  Value newState(Type type, StringRef name);
  Value changed(OpBuilder &builder, Location loc, Value a, Value b);
  void invalidateIf(OpBuilder &builder, Location loc,
                    ArrayRef<ActRegion *> targets, Value ne, const Twine &what);
  /// The bits of integer state `s` that region `t` reads, if it reads it
  /// only through bit extracts in its gate; else all of them.
  APInt readMask(Value s, ActRegion *t, unsigned width);
  /// Clears `full`'s flags, and each group's if the bits in its mask of
  /// `diff` (new ^ old) are not all zero (bit-level splitting).
  void invalidateSplit(
      OpBuilder &builder, Location loc, ArrayRef<ActRegion *> full,
      ArrayRef<std::pair<APInt, SmallVector<ActRegion *>>> groups, Value diff,
      const Twine &what);
  bool branchless(ArrayRef<ActRegion *> targets) const {
    return pass.branchless && targets.size() <= pass.branchless;
  }
  void invalidate(OpBuilder &builder, Location loc, ArrayRef<ActRegion *> targets,
                  const Twine &what);
  /// Packed flags: clears the bits of `targets` (if `ne` holds, without a
  /// branch, when given), one and-not per word they share.
  void clearPacked(OpBuilder &builder, Location loc,
                   ArrayRef<ActRegion *> targets, Value ne);
  std::string describe(Value state);
  unsigned numChangeCounters = 0;
};
} // namespace

//===----------------------------------------------------------------------===//
// Analysis
//===----------------------------------------------------------------------===//

/// An op the evaluation does not execute: an allocation, a constant, or a pure
/// op of the storage alone. It stays where it is, and dominates every
/// executable op of its block once those are moved behind it.
bool ModelActivity::isDecl(Operation *op) {
  if (isa<AllocStateOp, AllocMemoryOp, RootInputOp, RootOutputOp>(op))
    return true;
  if (op->getNumRegions() || !isMemoryEffectFree(op))
    return false;
  if (op->hasTrait<OpTrait::ConstantLike>())
    return true;
  return op->getNumOperands() &&
         llvm::all_of(op->getOperands(), [&](Value v) { return v == storage; });
}

/// An op left exactly where it is: the initial and final phases, terminators.
bool ModelActivity::isFixed(Operation *op) {
  return isa<InitialOp, FinalOp>(op) || op->hasTrait<OpTrait::IsTerminator>();
}

unsigned ModelActivity::weightOf(Operation *op) {
  if (op->hasTrait<OpTrait::ConstantLike>())
    return 0;
  unsigned w = 1;
  if (auto call = dyn_cast<CallOp>(op)) {
    auto it = arcWeight.find(call);
    if (it != arcWeight.end())
      return it->second;
    if (auto def = symbols.lookup<DefineOp>(call.getArc())) {
      unsigned n = 0;
      def.walk([&](Operation *x) { n += !x->hasTrait<OpTrait::ConstantLike>(); });
      w = std::max(1u, n);
    }
    arcWeight[call] = w;
    return w;
  }
  for (auto &region : op->getRegions())
    for (auto &block : region)
      for (auto &x : block)
        w += weightOf(&x);
  return w;
}

/// Whether `op` itself (not its nested ops) has an effect other than reading
/// or writing a state or memory.
static bool hasOwnEffect(Operation *op) {
  if (isa<StateReadOp, StateWriteOp, MemoryReadOp, MemoryWriteOp>(op))
    return false;
  if (auto effects = dyn_cast<MemoryEffectOpInterface>(op))
    return !effects.hasNoEffect();
  return !op->hasTrait<OpTrait::HasRecursiveMemoryEffects>();
}

void ModelActivity::analyzeOp(Operation *op, OpInfo &oi) {
  oi.weight = weightOf(op);
  op->walk([&](Operation *x) {
    if (auto r = dyn_cast<StateReadOp>(x))
      oi.reads.push_back(r.getState());
    else if (auto w = dyn_cast<StateWriteOp>(x))
      oi.writes.push_back(w.getState());
    else if (auto r = dyn_cast<MemoryReadOp>(x))
      oi.reads.push_back(r.getMemory());
    else if (auto w = dyn_cast<MemoryWriteOp>(x))
      oi.writes.push_back(w.getMemory());
    else if (hasOwnEffect(x)) {
      oi.effect = true;
      // Guarded if an `scf.if` marked on-change encloses it within `op`.
      bool guarded = false;
      for (Operation *p = x; p && p != op->getParentOp(); p = p->getParentOp())
        if (p->hasAttr(kOnChange)) {
          guarded = true;
          break;
        }
      oi.unguarded |= !guarded;
    }
  });
}

/// `op`'s ancestor (or itself) directly in `block`, or null.
Operation *ModelActivity::topLevelIn(Operation *op, Block *block) {
  while (op && op->getBlock() != block)
    op = op->getParentOp();
  return op;
}

ActRegion *ModelActivity::regionOfOp(Operation *op) {
  for (; op; op = op->getParentOp()) {
    auto it = regionOf.find(op);
    if (it != regionOf.end())
      return it->second;
  }
  return nullptr;
}

/// Moves into the body of a container the ops before it whose results only
/// the body uses (the old values its edge reads, computed ahead of it by
/// state lowering), so that they are computed only when the body executes and
/// in the regions that read them. A state read moves only where no write to
/// its state lies between; one also read outside is copied instead.
void ModelActivity::sinkIntoContainer(scf::IfOp ifOp) {
  Block *inner = ifOp.thenBlock();
  // The writes between an op and the container, per state.
  DenseSet<Value> writtenBetween;
  // Ops before the container, last first. A moved op goes to the body's start
  // (so the moved ops keep their order); its operands' users then are in the
  // body too, which the sweep sees as it reaches them.
  {
    Operation *prev = nullptr;
    for (Operation *op = ifOp->getPrevNode(); op; op = prev) {
      prev = op->getPrevNode();
      bool canMove = !isDecl(op) && !isFixed(op) && op->getNumResults() &&
                     !op->getNumRegions();
      if (canMove) {
        if (auto read = dyn_cast<StateReadOp>(op))
          canMove = !writtenBetween.contains(read.getState());
        else if (auto read = dyn_cast<MemoryReadOp>(op))
          canMove = !writtenBetween.contains(read.getMemory());
        else
          canMove = isMemoryEffectFree(op);
      }
      bool inside = false, outside = false;
      if (canMove)
        for (auto *user : op->getUsers()) {
          if (user != ifOp.getOperation() && ifOp->isProperAncestor(user))
            inside = true;
          else
            outside = true;
        }
      if (canMove && inside && !outside) {
        op->moveBefore(inner, inner->begin());
        ++pass.numSunk;
        continue;
      }
      if (canMove && inside && outside && isa<StateReadOp>(op)) {
        // Copy the read into the body for the uses there.
        OpBuilder b(inner, inner->begin());
        auto *copy = b.clone(*op);
        op->getResult(0).replaceUsesWithIf(
            copy->getResult(0), [&](OpOperand &use) {
              return use.getOwner() != copy &&
                     ifOp->isProperAncestor(use.getOwner());
            });
        ++pass.numSunk;
      }
      op->walk([&](Operation *x) {
        if (auto w = dyn_cast<StateWriteOp>(x))
          writtenBetween.insert(w.getState());
        else if (auto w = dyn_cast<MemoryWriteOp>(x))
          writtenBetween.insert(w.getMemory());
      });
    }
  }
}

/// Partitions `block` (the model's body, or a container's then-block) into
/// regions, recursively into its containers.
BlockPart *ModelActivity::partition(Block *block, BlockPart *parent,
                                    Operation *container) {
  parts.push_back(std::make_unique<BlockPart>());
  BlockPart *part = parts.back().get();
  part->block = block;
  part->parent = parent;
  part->container = container;

  // The executable ops, in their order.
  SmallVector<Operation *> ops;
  for (auto &op : *block)
    if (!isDecl(&op) && !isFixed(&op))
      ops.push_back(&op);
  if (ops.empty())
    return part;

  // Containers: at the model's top level, every `scf.if` without results or
  // else-block that is not an on-change guard. Its condition is computed on
  // every evaluation (the backward slice of its condition is pinned).
  for (auto *op : ops) {
    auto &oi = info[op];
    analyzeOp(op, oi);
    if (auto ifOp = dyn_cast<scf::IfOp>(op))
      oi.container = !parent && !ifOp.getNumResults() &&
                     ifOp.getElseRegion().empty() && !op->hasAttr(kOnChange);
    oi.pinned = oi.unguarded || oi.container ||
                (op->getNumRegions() && !isa<scf::IfOp>(op) &&
                 !isa<ExecuteOp>(op));
  }
  // The ops of the containers' conditions, and of the writes of the states
  // they read in this block (the previous clock of a clock edge, which a
  // driver may write too): computed on every evaluation, as before.
  {
    SmallVector<Operation *> work;
    for (auto *op : ops)
      if (info[op].container)
        if (auto *def = op->getOperand(0).getDefiningOp())
          work.push_back(def);
    DenseSet<Value> control;
    DenseSet<Operation *> seen;
    while (!work.empty()) {
      Operation *op = topLevelIn(work.pop_back_val(), block);
      if (!op || !info.count(op) || !seen.insert(op).second)
        continue;
      info[op].pinned = true;
      for (auto v : op->getOperands())
        if (auto *def = v.getDefiningOp())
          work.push_back(def);
      for (auto s : info[op].reads)
        if (control.insert(s).second)
          for (auto *x : ops)
            if (llvm::is_contained(info[x].writes, s))
              work.push_back(x);
    }
  }
  for (unsigned i = 0; i < ops.size(); ++i)
    info[ops[i]].pos = i;

  // Accesses per state (positions), and the side-effecting ops, for the
  // legality of moving an op to its users.
  DenseMap<Value, SmallVector<std::pair<unsigned, bool>>> access; // pos, write
  SmallVector<unsigned> effects;
  for (auto *op : ops) {
    auto &oi = info[op];
    for (auto s : oi.reads)
      access[s].push_back({oi.pos, false});
    for (auto s : oi.writes)
      access[s].push_back({oi.pos, true});
    if (oi.effect)
      effects.push_back(oi.pos);
  }

  // Atoms, from the last op: an op joins the atom of its users if they are
  // all in one atom, it is not pinned, and no op between it and that atom's
  // root (not in the atom) conflicts with it.
  SmallVector<int> atomOf(ops.size(), -1);
  SmallVector<unsigned> rootOf; // atom -> position of its root
  auto conflicts = [&](unsigned at, int atom) {
    unsigned root = rootOf[atom];
    auto &oi = info[ops[at]];
    auto between = [&](unsigned p) {
      return p > at && p < root && atomOf[p] != atom;
    };
    for (auto s : oi.reads)
      for (auto [p, w] : access[s])
        if (w && between(p))
          return true;
    for (auto s : oi.writes)
      for (auto [p, w] : access[s])
        if (between(p))
          return true;
    if (oi.effect)
      for (auto p : effects)
        if (between(p))
          return true;
    return false;
  };
  for (int i = ops.size() - 1; i >= 0; --i) {
    Operation *op = ops[i];
    auto &oi = info[op];
    int atom = -1;
    if (!oi.pinned) {
      bool one = true, any = false;
      for (auto *user : op->getUsers()) {
        Operation *top = topLevelIn(user, block);
        if (!top || !info.count(top) || info[top].pos == (unsigned)i)
          continue; // used outside this block, or by itself
        int a = atomOf[info[top].pos];
        if (a < 0 || (any && a != atom)) {
          one = false;
          break;
        }
        atom = a;
        any = true;
      }
      // An op used outside its block (inside a container of it, or not at
      // all) roots an atom of its own.
      for (auto *user : op->getUsers())
        if (!topLevelIn(user, block))
          one = false;
      if (!one || !any || info[ops[rootOf[atom]]].pinned ||
          conflicts(i, atom))
        atom = -1;
    }
    if (atom < 0) {
      atom = rootOf.size();
      rootOf.push_back(i);
    }
    atomOf[i] = atom;
  }

  // The final order: atoms by the position of their root, each atom's ops in
  // their order.
  SmallVector<SmallVector<Operation *>> atoms(rootOf.size());
  for (unsigned i = 0; i < ops.size(); ++i)
    atoms[atomOf[i]].push_back(ops[i]);
  SmallVector<unsigned> atomOrder(rootOf.size());
  for (unsigned a = 0; a < rootOf.size(); ++a)
    atomOrder[a] = a;
  llvm::sort(atomOrder,
             [&](unsigned a, unsigned b) { return rootOf[a] < rootOf[b]; });

  // Regions: a run of atoms that are not pinned is cut into regions where few
  // values cross (a dynamic program over the run);
  // a pinned atom is a region of its own, executed every time.
  auto newRegion = [&](bool gated) {
    regionStore.push_back(std::make_unique<ActRegion>());
    ActRegion *r = regionStore.back().get();
    r->block = part;
    r->gated = gated;
    part->regions.push_back(r);
    return r;
  };
  unsigned target = std::max(1u, (unsigned)pass.regionSize);
  unsigned limit = 2 * target;
  auto cutRun = [&](ArrayRef<unsigned> run) {
    unsigned n = run.size();
    // Per atom: its weight, the values it defines and the furthest atom of
    // the run reading each (n: read after the run or in another block), and
    // whether the value is cheap to copy (a state read).
    SmallVector<unsigned> w(n, 0);
    DenseMap<Operation *, unsigned> idx;
    for (unsigned k = 0; k < n; ++k)
      for (auto *op : atoms[run[k]]) {
        idx[op] = k;
        w[k] += info[op].weight;
      }
    SmallVector<SmallVector<std::pair<unsigned, float>>> outs(n);
    for (unsigned k = 0; k < n; ++k)
      for (auto *op : atoms[run[k]])
        for (auto v : op->getResults()) {
          unsigned last = k;
          for (auto *user : v.getUsers()) {
            Operation *top = topLevelIn(user, block);
            auto it = top ? idx.find(top) : idx.end();
            last = std::max(last, it == idx.end() ? n : it->second);
          }
          if (last > k)
            outs[k].push_back({last, isa<StateReadOp>(op) ? 0.25f : 1.0f});
        }
    // cost(i, j): the values defined in atoms i..j-1 read at j or later.
    const float overhead = 2.0f;
    SmallVector<float> best(n + 1, 1e30f);
    SmallVector<unsigned> from(n + 1, 0);
    best[0] = 0;
    for (unsigned j = 1; j <= n; ++j) {
      unsigned wsum = 0;
      float cost = 0;
      for (unsigned i = j; i-- > 0;) {
        wsum += w[i];
        if (wsum > limit && i + 1 < j)
          break;
        for (auto [last, c] : outs[i])
          if (last >= j)
            cost += c;
        // Below the target, a region pays its overhead in full.
        float pen = overhead + (wsum < target ? overhead * (target - wsum) /
                                                    float(target)
                                              : 0.0f);
        if (best[i] + cost + pen < best[j]) {
          best[j] = best[i] + cost + pen;
          from[j] = i;
        }
      }
    }
    SmallVector<unsigned> cuts;
    for (unsigned j = n; j > 0; j = from[j])
      cuts.push_back(j);
    std::reverse(cuts.begin(), cuts.end());
    unsigned i = 0;
    for (unsigned j : cuts) {
      ActRegion *r = newRegion(true);
      for (unsigned k = i; k < j; ++k)
        for (auto *op : atoms[run[k]]) {
          r->ops.push_back(op);
          r->weight += info[op].weight;
        }
      i = j;
    }
  };
  SmallVector<unsigned> run;
  for (unsigned a : atomOrder) {
    bool pinned = info[atoms[a].back()].pinned;
    if (!pinned) {
      run.push_back(a);
      continue;
    }
    if (!run.empty())
      cutRun(run);
    run.clear();
    ActRegion *r = newRegion(false);
    r->container = info[atoms[a].back()].container;
    r->ops = atoms[a];
    for (auto *op : r->ops)
      r->weight += info[op].weight;
  }
  if (!run.empty())
    cutRun(run);

  for (auto *r : part->regions)
    for (auto *op : r->ops) {
      part->ops.push_back(op);
      regionOf[op] = r;
    }

  // The containers' bodies.
  for (auto *r : part->regions)
    if (r->container) {
      auto ifOp = cast<scf::IfOp>(r->ops.back());
      partition(ifOp.thenBlock(), part, ifOp);
    }
  return part;
}

/// Global positions: every block's ops in their final order, a container's
/// body at the container's position.
void ModelActivity::numberPositions(BlockPart *part, unsigned &next) {
  for (auto *r : part->regions) {
    r->start = next;
    for (auto *op : r->ops) {
      gpos[op] = next++;
      if (r->container)
        for (auto &p : parts)
          if (p->container == op)
            numberPositions(p.get(), next);
    }
  }
}

//===----------------------------------------------------------------------===//
// Rewriting
//===----------------------------------------------------------------------===//

Value ModelActivity::newState(Type type, StringRef name) {
  OpBuilder b(model.getContext());
  if (lastAlloc)
    b.setInsertionPointAfter(lastAlloc);
  else
    b.setInsertionPointToStart(body);
  auto op = AllocStateOp::create(b, model.getLoc(), StateType::get(type),
                                 storage);
  if (!name.empty())
    op->setAttr("name", b.getStringAttr(name));
  lastAlloc = op;
  return op;
}

/// The ops computing `v` copied into a region starting at global position
/// `use`: -1 if they cannot be (an op with an effect, a read of a state written
/// in between, a value computed in a region), else their count, at most
/// `budget`. A constant or declaration costs nothing: it dominates the reader.
int ModelActivity::cloneCost(
    Value v, unsigned use, int budget,
    function_ref<bool(Value, unsigned, unsigned)> writtenBetween) {
  Operation *def = v.getDefiningOp();
  if (!def)
    return -1;
  if (!regionOfOp(def) && isDecl(topLevelIn(def, def->getBlock())))
    return 0;
  if (budget <= 0 || def->getNumRegions() || def->getNumResults() != 1 ||
      !gpos.count(def))
    return -1;
  if (auto read = dyn_cast<StateReadOp>(def))
    return writtenBetween(read.getState(), gpos[def], use) ? -1 : 1;
  if (!isMemoryEffectFree(def))
    return -1;
  int cost = 1;
  for (auto operand : def->getOperands()) {
    int c = cloneCost(operand, use, budget - cost, writtenBetween);
    if (c < 0)
      return -1;
    cost += c;
  }
  return cost <= budget ? cost : -1;
}

/// The states a copy of `v`'s computation reads (`v` one that cloneCost
/// allows: a few ops over state reads and declarations).
void ModelActivity::cloneReads(Value v, SmallVectorImpl<Value> &states) {
  Operation *def = v.getDefiningOp();
  if (!def || !regionOfOp(def))
    return;
  if (auto read = dyn_cast<StateReadOp>(def)) {
    states.push_back(read.getState());
    return;
  }
  for (auto operand : def->getOperands())
    cloneReads(operand, states);
}

Value ModelActivity::cloneInto(OpBuilder &b, Value v, IRMapping &map) {
  if (auto m = map.lookupOrNull(v))
    return m;
  Operation *def = v.getDefiningOp();
  if (!def || !regionOfOp(def))
    return v;
  for (auto operand : def->getOperands())
    cloneInto(b, operand, map);
  Operation *copy = b.clone(*def, map);
  ++pass.numClones;
  return copy->getResult(cast<OpResult>(v).getResultNumber());
}

/// `a != b`, comparing as integers; null if the type has no bit width.
Value ModelActivity::changed(OpBuilder &builder, Location loc, Value a,
                             Value b) {
  Type type = a.getType();
  if (!isa<IntegerType>(type)) {
    int64_t width = hw::getBitWidth(type);
    if (width <= 0)
      return {};
    auto intType = builder.getIntegerType(width);
    a = hw::BitcastOp::create(builder, loc, intType, a);
    b = hw::BitcastOp::create(builder, loc, intType, b);
    created.insert(a.getDefiningOp());
    created.insert(b.getDefiningOp());
  }
  auto ne = comb::ICmpOp::create(builder, loc, comb::ICmpPredicate::ne, a, b);
  created.insert(ne);
  return ne;
}

void ModelActivity::clearPacked(OpBuilder &builder, Location loc,
                                ArrayRef<ActRegion *> targets, Value ne) {
  llvm::MapVector<Value, APInt> words;
  for (auto *t : targets) {
    auto it = words.try_emplace(t->flag, APInt(64, 0)).first;
    it->second.setBit(t->bit);
  }
  auto i64 = builder.getI64Type();
  for (auto &[word, mask] : words) {
    Value keep;
    if (ne) {
      // ~(mask & sext(ne)): all ones unless ne
      auto m = hw::ConstantOp::create(builder, loc, mask);
      auto rep = comb::ReplicateOp::create(builder, loc, i64, ne);
      auto sel = comb::AndOp::create(builder, loc, m, rep);
      auto ones = hw::ConstantOp::create(builder, loc, APInt::getAllOnes(64));
      auto inv = comb::XorOp::create(builder, loc, sel, ones);
      for (Operation *x : {m.getOperation(), rep.getOperation(),
                           sel.getOperation(), ones.getOperation(),
                           inv.getOperation()})
        created.insert(x);
      keep = inv;
    } else {
      auto inv = hw::ConstantOp::create(builder, loc, ~mask);
      created.insert(inv);
      keep = inv;
    }
    auto w = StateReadOp::create(builder, loc, word);
    auto nw = comb::AndOp::create(builder, loc, w, keep);
    created.insert(w);
    created.insert(nw);
    created.insert(StateWriteOp::create(builder, loc, word, nw));
  }
}

/// Clears the flags of `targets`. With stats, also counts the change in a
/// state named act$c<n>$<what>$t<targets>.
void ModelActivity::invalidate(OpBuilder &builder, Location loc,
                               ArrayRef<ActRegion *> targets,
                               const Twine &what) {
  if (pass.packed)
    clearPacked(builder, loc, targets, Value());
  else
    for (auto *t : targets)
      created.insert(StateWriteOp::create(builder, loc, t->flag, falseVal));
  if (!pass.stats)
    return;
  Value counter = newState(builder.getI64Type(),
                           ("act$c" + Twine(numChangeCounters++) + "$" + what +
                            "$t" + Twine(targets.size()))
                               .str());
  auto n = StateReadOp::create(builder, loc, counter);
  auto one = hw::ConstantOp::create(builder, loc, builder.getI64Type(), 1);
  auto add = comb::AddOp::create(builder, loc, n, one);
  created.insert(n);
  created.insert(add);
  created.insert(StateWriteOp::create(builder, loc, counter, add));
}

/// Clears the flags of `targets` if `ne` holds, without a branch: each flag
/// and-ed with !ne (a set flag means clean). With stats, counts the change.
void ModelActivity::invalidateIf(OpBuilder &builder, Location loc,
                                 ArrayRef<ActRegion *> targets, Value ne,
                                 const Twine &what) {
  if (pass.packed) {
    clearPacked(builder, loc, targets, ne);
  } else {
    auto eq = comb::XorOp::create(builder, loc, ne, trueVal);
    created.insert(eq);
    for (auto *t : targets) {
      auto f = StateReadOp::create(builder, loc, t->flag);
      auto nf = comb::AndOp::create(builder, loc, f, eq);
      created.insert(f);
      created.insert(nf);
      created.insert(StateWriteOp::create(builder, loc, t->flag, nf));
    }
  }
  if (!pass.stats)
    return;
  Value counter = newState(builder.getI64Type(),
                           ("act$c" + Twine(numChangeCounters++) + "$" + what +
                            "$t" + Twine(targets.size()))
                               .str());
  auto n = StateReadOp::create(builder, loc, counter);
  auto zero = hw::ConstantOp::create(builder, loc, builder.getIntegerType(63), 0);
  auto inc = comb::ConcatOp::create(builder, loc, zero, ne);
  auto add = comb::AddOp::create(builder, loc, n, inc);
  for (Operation *x : {n.getOperation(), zero.getOperation(), inc.getOperation(),
                       add.getOperation()})
    created.insert(x);
  created.insert(StateWriteOp::create(builder, loc, counter, add));
}

APInt ModelActivity::readMask(Value s, ActRegion *t, unsigned width) {
  APInt all = APInt::getAllOnes(width), mask(width, 0);
  if (!t->gated || !t->ifOp)
    return all;
  bool any = false, whole = false;
  t->ifOp.thenBlock()->walk([&](StateReadOp read) {
    if (whole || read.getState() != s)
      return;
    any = true;
    for (Operation *user : read->getUsers()) {
      auto ex = dyn_cast<comb::ExtractOp>(user);
      if (!ex) {
        whole = true;
        return;
      }
      unsigned w = cast<IntegerType>(ex.getType()).getWidth();
      mask.setBits(ex.getLowBit(), ex.getLowBit() + w);
    }
  });
  return any && !whole ? mask : all;
}

void ModelActivity::invalidateSplit(
    OpBuilder &builder, Location loc, ArrayRef<ActRegion *> full,
    ArrayRef<std::pair<APInt, SmallVector<ActRegion *>>> groups, Value diff,
    const Twine &what) {
  if (!full.empty())
    invalidate(builder, loc, full, what);
  for (auto &g : groups) {
    auto m = hw::ConstantOp::create(builder, loc, g.first);
    auto masked = comb::AndOp::create(builder, loc, diff, m);
    auto zero = hw::ConstantOp::create(builder, loc, APInt(g.first.getBitWidth(), 0));
    auto ne = comb::ICmpOp::create(builder, loc, comb::ICmpPredicate::ne, masked, zero);
    for (Operation *x : {m.getOperation(), masked.getOperation(),
                         zero.getOperation(), ne.getOperation()})
      created.insert(x);
    ++pass.numSplit;
    invalidateIf(builder, loc, g.second, ne, what + "$bits");
  }
}

/// A state or memory for a stats counter's name: its name, else its kind
/// and its position among the model's allocations.
std::string ModelActivity::describe(Value state) {
  Operation *def = state.getDefiningOp();
  if (!def)
    return "arg";
  if (auto name = def->getAttrOfType<StringAttr>("name"))
    return name.str();
  if (auto in = dyn_cast<RootInputOp>(def))
    return ("in:" + in.getName()).str();
  if (auto out = dyn_cast<RootOutputOp>(def))
    return ("out:" + out.getName()).str();
  unsigned k = 0;
  for (auto &op : *body) {
    if (&op == def)
      break;
    k += isa<AllocStateOp, AllocMemoryOp>(op);
  }
  return (isa<AllocMemoryOp>(def) ? "mem#" : "state#") + std::to_string(k);
}

/// Whether `t`'s type can be kept in a state and compared.
static bool storable(Type t) {
  return isa<IntegerType>(t) || (!isa<seq::ClockType>(t) && hw::getBitWidth(t) > 0);
}

LogicalResult ModelActivity::run() {
  body = &model.getBodyBlock();
  storage = body->getArgument(0);

  // Containers first: sink the ops only their bodies read.
  for (auto &op : llvm::make_early_inc_range(*body))
    if (auto ifOp = dyn_cast<scf::IfOp>(&op))
      if (!ifOp.getNumResults() && ifOp.getElseRegion().empty() &&
          !op.hasAttr(kOnChange))
        sinkIntoContainer(ifOp);

  // New states go after the last allocation.
  for (auto &op : *body) {
    if (!declPoint && !isDecl(&op) && !isFixed(&op))
      declPoint = &op;
    if (isa<AllocStateOp, AllocMemoryOp, RootInputOp, RootOutputOp>(op))
      lastAlloc = &op;
  }
  if (!declPoint)
    return success();

  partition(body, nullptr, nullptr);
  unsigned next = 0;
  for (auto &p : parts)
    if (!p->parent)
      numberPositions(p.get(), next);

  // Crossings: per value read in a region other than the one computing it,
  // either a copy of it in the reader (a state read no write separates from
  // the reader) or a state of its own (a slot) the computing region writes.
  // The writes per state, by global position.
  DenseMap<Value, SmallVector<unsigned>> writesAt;
  for (auto &p : parts)
    for (auto *op : p->ops)
      if (!info[op].container)
        for (auto s : info[op].writes)
          writesAt[s].push_back(gpos[op]);
  auto writtenBetween = [&](Value s, unsigned a, unsigned b) {
    for (auto p : writesAt.lookup(s))
      if (p > a && p < b)
        return true;
    return false;
  };

  struct Crossing {
    Value value;
    ActRegion *from;
    SmallVector<ActRegion *> readers;    // regions reading it (any kind)
    DenseMap<ActRegion *, bool> copyIn;  // per reader: copy instead of the slot
    Value slot;
  };
  llvm::MapVector<Value, Crossing> crossings;
  for (auto &p : parts)
    for (auto *r : p->regions)
      for (auto *op : r->ops) {
        if (r->container)
          continue; // its body's regions read for it; its condition is pinned
        auto visit = [&](Value v) {
          auto *def = v.getDefiningOp();
          if (!def)
            return;
          ActRegion *from = regionOfOp(def);
          if (!from || from == r)
            return;
          // Both executed whenever their blocks are, in order (the producer's
          // block is the reader's or encloses it): the value dominates.
          if (!from->gated && !r->gated)
            return;
          auto &c = crossings[v];
          c.value = v;
          c.from = from;
          if (!llvm::is_contained(c.readers, r))
            c.readers.push_back(r);
        };
        op->walk([&](Operation *x) {
          for (auto v : x->getOperands())
            if (!op->isAncestor(v.getParentBlock()->getParentOp()) ||
                v.getParentBlock() == op->getBlock())
              visit(v);
        });
      }

  // Decide; give up on the model if a value can be neither copied nor kept.
  // A copy is a state read, or a few pure ops over such reads and constants.
  const int copyBudget = 4;
  for (auto &[v, c] : crossings) {
    bool needSlot = false;
    for (auto *r : c.readers) {
      bool copy = cloneCost(v, r->start, copyBudget, writtenBetween) > 0;
      c.copyIn[r] = copy;
      needSlot |= !copy;
    }
    if (needSlot && !storable(v.getType())) {
      model.emitRemark("arc-activity: a value of type ")
          << v.getType() << " crosses regions; model left as it is";
      return success();
    }
  }

  // Regions the profile found executed about every cycle: not gated (their
  // flag and the compares of what only they read would be overhead).
  if (auto it = pass.hot.find(model.getSymName()); it != pass.hot.end()) {
    unsigned candidate = 0;
    for (auto &p : parts)
      for (auto *r : p->regions)
        if (r->gated) {
          if (it->second.contains(candidate)) {
            r->gated = false;
            ++pass.numHot;
          }
          ++candidate;
        }
  }

  // Flags.
  unsigned nflags = 0;
  SmallVector<Value> words; // packed: the flag words
  for (auto &p : parts)
    for (auto *r : p->regions)
      if (r->gated) {
        r->id = nflags++;
        if (pass.packed) {
          if (r->id / 64 >= words.size())
            words.push_back(newState(OpBuilder(model).getI64Type(),
                                     ("act$" + Twine(words.size())).str()));
          r->flag = words[r->id / 64];
          r->bit = r->id % 64;
        } else {
          r->flag = newState(OpBuilder(model).getI1Type(),
                             ("act$" + Twine(r->id)).str());
        }
        if (pass.stats)
          r->counter = newState(OpBuilder(model).getI64Type(),
                                ("act$n" + Twine(r->id) + "$w" +
                                 Twine(r->weight))
                                    .str());
      } else {
        pass.numAlways += r->ops.size();
      }
  pass.numRegions += nflags;
  if (!nflags)
    return success();
  {
    OpBuilder b(body, body->begin());
    trueVal = hw::ConstantOp::create(b, model.getLoc(), b.getI1Type(), 1);
    falseVal = hw::ConstantOp::create(b, model.getLoc(), b.getI1Type(), 0);
  }
  // With stats, the model's evaluations too (act$e), the denominator of the
  // regions' counts.
  if (pass.stats) {
    Value evals = newState(OpBuilder(model).getI64Type(), "act$e");
    OpBuilder b(model.getContext());
    if (!body->empty() && body->back().hasTrait<OpTrait::IsTerminator>())
      b.setInsertionPoint(&body->back());
    else
      b.setInsertionPointToEnd(body);
    auto loc = model.getLoc();
    auto n = StateReadOp::create(b, loc, evals);
    auto one = hw::ConstantOp::create(b, loc, b.getI64Type(), 1);
    auto add = comb::AddOp::create(b, loc, n, one);
    created.insert(n);
    created.insert(one);
    created.insert(add);
    created.insert(StateWriteOp::create(b, loc, evals, add));
  }

  // Readers and writers per state (a copied read makes its reader a reader).
  DenseMap<Value, SetVector<ActRegion *>> readers, writers;
  for (auto &p : parts)
    for (auto *r : p->regions)
      if (!r->container)
        for (auto *op : r->ops) {
          for (auto s : info[op].reads)
            readers[s].insert(r);
          for (auto s : info[op].writes)
            writers[s].insert(r);
        }
  for (auto &entry : crossings) {
    Value v = entry.first;
    auto &c = entry.second;
    if (llvm::none_of(c.readers, [&](ActRegion *r) { return c.copyIn[r]; }))
      continue;
    SmallVector<Value> states;
    cloneReads(v, states);
    for (auto *r : c.readers)
      if (c.copyIn[r])
        for (auto s : states)
          readers[s].insert(r);
  }
  // The flags to clear when region `r` changes state `s`.
  auto targetsOf = [&](Value s, ActRegion *r) {
    SmallVector<ActRegion *> t;
    for (auto *x : readers.lookup(s))
      if (x->gated)
        t.push_back(x);
    for (auto *x : writers.lookup(s))
      if (x->gated && x != r && !llvm::is_contained(t, x))
        t.push_back(x);
    return t;
  };

  // Build: per block, the ops in their final order at the block's end, each
  // gated region in its `scf.if`.
  for (auto &p : parts) {
    Block *block = p->block;
    Operation *term =
        block->empty() || !block->back().hasTrait<OpTrait::IsTerminator>()
            ? nullptr
            : &block->back();
    for (auto *r : p->regions) {
      auto place = [&](Operation *op) {
        if (term)
          op->moveBefore(term);
        else
          op->moveBefore(block, block->end());
      };
      if (!r->gated) {
        for (auto *op : r->ops)
          place(op);
        continue;
      }
      // if (!flag) { flag = 1; ops }
      Location loc = r->ops.front()->getLoc();
      OpBuilder b(model.getContext());
      if (term)
        b.setInsertionPoint(term);
      else
        b.setInsertionPointToEnd(block);
      auto flag = StateReadOp::create(b, loc, r->flag);
      created.insert(flag);
      Value dirty;
      if (pass.packed) {
        auto bitv = hw::ConstantOp::create(b, loc, APInt(64, 1).shl(r->bit));
        auto zero = hw::ConstantOp::create(b, loc, APInt(64, 0));
        auto set = comb::AndOp::create(b, loc, flag, bitv);
        auto ne = comb::ICmpOp::create(b, loc, comb::ICmpPredicate::eq, set, zero);
        for (Operation *x : {bitv.getOperation(), zero.getOperation(),
                             set.getOperation(), ne.getOperation()})
          created.insert(x);
        dirty = ne;
      } else {
        auto x = comb::XorOp::create(b, loc, flag, trueVal);
        created.insert(x);
        dirty = x;
      }
      auto ifOp = scf::IfOp::create(b, loc, TypeRange{}, dirty, false);
      r->ifOp = ifOp;
      b.setInsertionPoint(ifOp.thenBlock()->getTerminator());
      if (pass.packed) {
        auto w = StateReadOp::create(b, loc, r->flag);
        auto bitv = hw::ConstantOp::create(b, loc, APInt(64, 1).shl(r->bit));
        auto nw = comb::OrOp::create(b, loc, w, bitv);
        for (Operation *x : {w.getOperation(), bitv.getOperation(),
                             nw.getOperation()})
          created.insert(x);
        created.insert(StateWriteOp::create(b, loc, r->flag, nw));
      } else {
        created.insert(StateWriteOp::create(b, loc, r->flag, trueVal));
      }
      if (r->counter) {
        auto n = StateReadOp::create(b, loc, r->counter);
        auto one = hw::ConstantOp::create(b, loc, b.getI64Type(), 1);
        auto add = comb::AddOp::create(b, loc, n, one);
        created.insert(n);
        created.insert(add);
        created.insert(StateWriteOp::create(b, loc, r->counter, add));
      }
      for (auto *op : r->ops)
        op->moveBefore(ifOp.thenBlock()->getTerminator());
    }
  }

  // Crossings: the readers' copies or slot reads at their start, the
  // writer's slot update after the value's definition. The copies are made
  // from the original ops, all of them before any use is replaced.
  SmallVector<std::tuple<Value, ActRegion *, Value>> repls;
  for (auto &entry : crossings) {
    Value v = entry.first;
    auto &c = entry.second;
    Operation *def = v.getDefiningOp();
    bool anySlot = llvm::any_of(c.readers, [&](ActRegion *r) { return !c.copyIn[r]; });
    if (anySlot) {
      c.slot = newState(v.getType(), "");
      ++pass.numSlots;
      OpBuilder b(def->getContext());
      b.setInsertionPointAfter(topLevelIn(def, def->getBlock()));
      auto loc = def->getLoc();
      auto old = StateReadOp::create(b, loc, c.slot);
      created.insert(old);
      SmallVector<ActRegion *> targets;
      for (auto *r : c.readers)
        if (!c.copyIn[r] && r->gated)
          targets.push_back(r);
      if (targets.empty()) {
        created.insert(StateWriteOp::create(b, loc, c.slot, v));
      } else if (branchless(targets)) {
        auto ne = changed(b, loc, v, old);
        created.insert(StateWriteOp::create(b, loc, c.slot, v));
        invalidateIf(b, loc, targets, ne,
                     "slot:r" + Twine(c.from->gated ? (int)c.from->id : -1));
      } else {
        auto ne = changed(b, loc, v, old);
        auto ifOp = scf::IfOp::create(b, loc, TypeRange{}, ne, false);
        created.insert(ifOp);
        b.setInsertionPoint(ifOp.thenBlock()->getTerminator());
        created.insert(StateWriteOp::create(b, loc, c.slot, v));
        invalidate(b, loc, targets,
                   "slot:r" + Twine(c.from->gated ? (int)c.from->id : -1));
      }
    }
    for (auto *r : c.readers) {
      // Where the reader starts: its gate's body, else before its first op
      // that reads the value.
      OpBuilder b(def->getContext());
      if (r->gated) {
        b.setInsertionPointToStart(r->ifOp.thenBlock());
      } else {
        Operation *first = nullptr;
        for (auto *op : r->ops)
          if (llvm::any_of(v.getUsers(), [&](Operation *u) {
                return op->isAncestor(u);
              })) {
            first = op;
            break;
          }
        b.setInsertionPoint(first);
      }
      Value repl;
      if (c.copyIn[r]) {
        IRMapping map;
        repl = cloneInto(b, v, map);
      } else {
        repl = StateReadOp::create(b, def->getLoc(), c.slot);
        created.insert(repl.getDefiningOp());
      }
      repls.push_back({v, r, repl});
    }
  }
  for (auto [v, r, repl] : repls)
    v.replaceUsesWithIf(repl, [&, r = r](OpOperand &use) {
      return regionOfOp(use.getOwner()) == r;
    });

  // Writes: compare, and on a change write and clear the flags of the
  // regions reading (or also writing) the state.
  for (auto &p : parts)
    for (auto *r : p->regions) {
      if (r->container)
        continue;
      SmallVector<Operation *> writes;
      for (auto *op : r->ops)
        op->walk([&](Operation *x) {
          if (!created.contains(x) && isa<StateWriteOp, MemoryWriteOp>(x))
            writes.push_back(x);
        });
      for (auto *x : writes) {
        Value s;
        if (auto sw = dyn_cast<StateWriteOp>(x))
          s = sw.getState();
        else
          s = cast<MemoryWriteOp>(x).getMemory();
        auto targets = targetsOf(s, r);
        if (targets.empty())
          continue;
        OpBuilder b(x);
        auto loc = x->getLoc();
        Value old, val;
        if (auto w = dyn_cast<StateWriteOp>(x)) {
          old = StateReadOp::create(b, loc, w.getState());
          val = w.getValue();
        } else {
          auto mw = cast<MemoryWriteOp>(x);
          old = MemoryReadOp::create(b, loc, mw.getMemory(), mw.getAddress());
          val = mw.getData();
        }
        created.insert(old.getDefiningOp());
        Value ne = changed(b, loc, val, old);
        if (!ne) {
          // Not comparable: every write counts as a change.
          b.setInsertionPointAfter(x);
          invalidate(b, loc, targets, "w:" + (pass.stats ? describe(s) : ""));
          continue;
        }
        if (branchless(targets)) {
          b.setInsertionPointAfter(x);
          invalidateIf(b, loc, targets, ne,
                       "w:" + (pass.stats ? describe(s) : ""));
          continue;
        }
        // (bit-level splitting: a target that reads only some bits of an
        // integer state is cleared only if one of those bits changed)
        SmallVector<ActRegion *> full;
        SmallVector<std::pair<APInt, SmallVector<ActRegion *>>> groups;
        auto intType = dyn_cast<IntegerType>(val.getType());
        for (auto *t : targets) {
          if (!pass.splitBits || !intType || isa<MemoryWriteOp>(x)) {
            full.push_back(t);
            continue;
          }
          APInt m = readMask(s, t, intType.getWidth());
          if (m.isAllOnes()) {
            full.push_back(t);
            continue;
          }
          auto it = llvm::find_if(groups, [&](auto &g) { return g.first == m; });
          if (it == groups.end())
            groups.push_back({m, {t}});
          else
            it->second.push_back(t);
        }
        auto ifOp = scf::IfOp::create(b, loc, TypeRange{}, ne, false);
        created.insert(ifOp);
        x->moveBefore(ifOp.thenBlock()->getTerminator());
        b.setInsertionPoint(ifOp.thenBlock()->getTerminator());
        if (groups.empty()) {
          invalidate(b, loc, targets, "w:" + (pass.stats ? describe(s) : ""));
          continue;
        }
        auto diff = comb::XorOp::create(b, loc, val, old);
        created.insert(diff);
        invalidateSplit(b, loc, full, groups, diff,
                        "w:" + (pass.stats ? describe(s) : ""));
      }
    }

  // Inputs: compared with their previous value on every evaluation of the
  // block reading them: the model's body, or a container's body if only its
  // regions read the input (an input only the clock edge reads is compared on
  // edges only: between them, its readers do not execute).
  {
    // Per block, the op the comparisons go before: its first executable op
    // (a region's gate included: its flag is read after them).
    DenseMap<Block *, Operation *> anchors;
    auto anchorOf = [&](Block *block) -> Operation * {
      auto it = anchors.find(block);
      if (it != anchors.end())
        return it->second;
      Operation *first = nullptr;
      for (auto &op : *block)
        if (!isDecl(&op) && !isFixed(&op)) {
          first = &op;
          break;
        }
      if (!first && block->mightHaveTerminator())
        first = block->getTerminator();
      anchors[block] = first;
      return first;
    };
    for (auto &op : *body) {
      auto in = dyn_cast<RootInputOp>(&op);
      if (!in)
        continue;
      auto targets = targetsOf(in.getState(), nullptr);
      if (targets.empty())
        continue;
      Type type = cast<StateType>(in.getState().getType()).getType();
      if (!storable(type))
        return model.emitError("arc-activity: input ")
               << in.getName() << " of type " << type
               << " is read by a gated region";
      ++pass.numInputs;
      // A container's body if every reader is in it, else the model's.
      BlockPart *home = targets.front()->block;
      for (auto *t : targets)
        if (t->block != home)
          home = nullptr;
      Block *block = home && home->container ? home->block : body;
      if (block != body)
        ++pass.numInputsInEdge;
      OpBuilder b(model.getContext());
      if (Operation *at = anchorOf(block))
        b.setInsertionPoint(at);
      else
        b.setInsertionPointToEnd(block);
      auto loc = in.getLoc();
      Value last = newState(type, "");
      auto now = StateReadOp::create(b, loc, in.getState());
      auto prev = StateReadOp::create(b, loc, last);
      created.insert(now);
      created.insert(prev);
      auto ne = changed(b, loc, now, prev);
      if (branchless(targets)) {
        created.insert(StateWriteOp::create(b, loc, last, now));
        invalidateIf(b, loc, targets, ne, "in:" + in.getName());
        continue;
      }
      auto ifOp = scf::IfOp::create(b, loc, TypeRange{}, ne, false);
      created.insert(ifOp);
      b.setInsertionPoint(ifOp.thenBlock()->getTerminator());
      created.insert(StateWriteOp::create(b, loc, last, now));
      invalidate(b, loc, targets, "in:" + in.getName());
    }
  }

  // The ops copies left unused (a value every reader copied), then the gated
  // regions left with nothing to do but set their flag: gone, with every write
  // of their flag.
  for (auto &p : parts)
    for (auto *r : p->regions) {
      if (!r->gated)
        continue;
      Block *then = r->ifOp.thenBlock();
      bool erased = true;
      while (erased) {
        erased = false;
        for (auto &op : llvm::make_early_inc_range(llvm::reverse(*then)))
          if (op.use_empty() && !op.hasTrait<OpTrait::IsTerminator>() &&
              (isa<StateReadOp, MemoryReadOp>(op) || isMemoryEffectFree(&op)) &&
              !op.getNumRegions()) {
            op.erase();
            erased = true;
          }
      }
      bool idle = llvm::all_of(*then, [&](Operation &op) {
        if (op.hasTrait<OpTrait::IsTerminator>() || isMemoryEffectFree(&op))
          return true;
        if (auto w = dyn_cast<StateWriteOp>(op))
          return w.getState() == r->flag || w.getState() == r->counter;
        return isa<StateReadOp>(op) &&
               (cast<StateReadOp>(op).getState() == r->counter ||
                (pass.packed && cast<StateReadOp>(op).getState() == r->flag));
      });
      if (!idle)
        continue;
      Value cond = r->ifOp.getCondition();
      r->ifOp.erase();
      if (pass.packed) {
        // Its test of the word goes; the word stays (other regions' bits),
        // and so do the clears of its bit (no effect on the others).
        SmallVector<Operation *> dead;
        if (auto *d = cond.getDefiningOp())
          dead.push_back(d);
        while (!dead.empty()) {
          Operation *d = dead.pop_back_val();
          if (!d->use_empty() || d->getNumRegions() ||
              !(isa<StateReadOp>(d) || isMemoryEffectFree(d)))
            continue;
          for (auto operand : d->getOperands())
            if (auto *o = operand.getDefiningOp())
              dead.push_back(o);
          d->erase();
        }
        ++pass.numIdle;
        continue;
      }
      if (auto *x = cond.getDefiningOp(); x && x->use_empty()) {
        Value f = x->getOperand(0);
        x->erase();
        if (auto *y = f.getDefiningOp(); y && y->use_empty())
          y->erase();
      }
      // (its writes first, with what only they used: a branchless change's
      // and of the flag's read; then its reads)
      for (auto *user : llvm::make_early_inc_range(r->flag.getUsers())) {
        auto w = dyn_cast<StateWriteOp>(user);
        if (!w)
          continue;
        Value v = w.getValue();
        w.erase();
        SmallVector<Operation *> dead;
        if (auto *d = v.getDefiningOp())
          dead.push_back(d);
        while (!dead.empty()) {
          Operation *d = dead.pop_back_val();
          if (!d->use_empty() || d->getNumRegions() ||
              !(isa<StateReadOp>(d) || isMemoryEffectFree(d)))
            continue;
          for (auto operand : d->getOperands())
            if (auto *o = operand.getDefiningOp())
              dead.push_back(o);
          d->erase();
        }
      }
      for (auto *user : llvm::make_early_inc_range(r->flag.getUsers()))
        user->erase();
      r->flag.getDefiningOp()->erase();
      ++pass.numIdle;
    }
  return success();
}

void ActivityPass::runOnOperation() {
  SymbolTable symbols(getOperation());
  // The profile: lines `<model> <region> <executions per cycle>`.
  if (!profile.empty()) {
    auto buf = llvm::MemoryBuffer::getFile(profile);
    if (!buf) {
      getOperation().emitError("arc-activity: cannot read profile ") << profile;
      return signalPassFailure();
    }
    SmallVector<StringRef> lines;
    (*buf)->getBuffer().split(lines, '\n', -1, false);
    for (auto line : lines) {
      SmallVector<StringRef> f;
      line.split(f, ' ', -1, false);
      unsigned id;
      double rate;
      if (f.size() < 3 || f[1].getAsInteger(10, id) || f[2].getAsDouble(rate))
        continue;
      if (rate >= hotRate)
        hot[f[0]].insert(id);
    }
  }
  for (auto model : getOperation().getOps<ModelOp>()) {
    ModelActivity activity(model, symbols, *this);
    if (failed(activity.run()))
      return signalPassFailure();
  }
}
