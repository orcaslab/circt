//===- InferRegisterArrays.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Turns groups of registers that a design writes through a decoded index into
// `seq.firmem` memories with indexed read and write ports.
//
// Frontends lower a register array with a dynamically indexed write
// (`r[idx] <= d`) to one register per element, each with its own copy of the
// write logic selected by `idx == k`, and a dynamically indexed read to a mux
// tree over the elements. Evaluating that costs a write decoder and a select
// per element, every cycle. As a memory it costs one store per write port and
// one load per read.
//
// The registers of a module whose next states read decoders `icmp eq X, k`
// are grouped by the structure of their next-state logic, with the element
// abstracted: a decoder is a select of X, the register itself is the old
// value, every other value is itself. Registers with one structure whose
// decoders use one constant k each, k = 0..N-1, are the N words of a field.
// Such a field is converted when, with every select false, its next state
// folds to the old value, so that a word changes only when an index selects
// it. Each decoded signal X becomes a write port at address X whose data is
// the next state with the select of X true and the select of every other
// port's index Y equal to `Y == X`: ports writing the same word write the
// same value, so their priority is kept. Reads see the values from before the
// clock edge, as register reads do. A mux tree that selects words by the bits
// of an index becomes a read at that index; every other use reads its word
// at a constant address.
//
// The memories read combinationally (latency 0) and write at the clock edge
// (latency 1), as the registers did. A write port's enable excludes index
// values past the last word, which no decoder selects. Registers
// (`seq.firreg`, `seq.compreg`) with a reset, a preset or initial value or an
// inner symbol are left alone. Like the registers, the memories start out
// undefined.
//
//===----------------------------------------------------------------------===//

#include "circt/Dialect/Arc/ArcPasses.h"
#include "circt/Dialect/Comb/CombOps.h"
#include "circt/Dialect/HW/HWOps.h"
#include "circt/Dialect/Seq/SeqOps.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/Pass/Pass.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/Support/Debug.h"

#include <deque>
#include <map>

#define DEBUG_TYPE "arc-infer-register-arrays"

namespace circt {
namespace arc {
#define GEN_PASS_DEF_INFERREGISTERARRAYS
#include "circt/Dialect/Arc/ArcPasses.h.inc"
} // namespace arc
} // namespace circt

using namespace mlir;
using namespace circt;
using namespace arc;

namespace {

/// A node of a register's next-state structure.
struct Node {
  enum Kind { Self, Select, Leaf, Op };
  Kind kind;
  unsigned id;           // structural identity (equal ids: equal structure)
  Value value;           // the value in the register's own logic
  Value index;           // Select: the decoded signal
  SmallVector<Node *, 3> operands; // Op: one per operand of value's op
};

/// A register: a `seq.firreg` or a `seq.compreg`.
struct Reg {
  Operation *op = nullptr;
  Reg() = default;
  Reg(Operation *op) : op(op) {}
  explicit operator bool() const { return op; }
  Value getResult() const { return op->getResult(0); }
  Value getNext() const { return op->getOperand(0); }
  Value getClk() const { return op->getOperand(1); }
  Type getType() const { return getResult().getType(); }
  Location getLoc() const { return op->getLoc(); }
  StringAttr getNameAttr() const {
    return op->getAttrOfType<StringAttr>("name");
  }
  Operation *operator->() const { return op; }
  void erase() { op->erase(); }
  /// Whether the register only holds what its next state computes: no
  /// reset, preset or initial value and no inner symbol.
  static bool isPlain(Operation *op) {
    if (auto reg = dyn_cast<seq::FirRegOp>(op))
      return !reg.hasReset() && !reg.hasPresetValue() && !reg.getInnerSymAttr();
    if (auto reg = dyn_cast<seq::CompRegOp>(op))
      return !reg.getReset() && !reg.getInitialValue() &&
             !reg.getInnerSymAttr();
    return false;
  }
};

/// The next-state structure of one register.
struct Word {
  Reg reg;
  Node *root = nullptr;
  uint64_t row = 0;
};

/// A lattice value of the evaluation with every select false.
struct Fold {
  enum Kind { Unknown, Self, Const } kind = Unknown;
  APInt value;
  static Fold unknown() { return Fold(); }
  static Fold self() {
    Fold f;
    f.kind = Self;
    return f;
  }
  static Fold constant(APInt v) {
    Fold f;
    f.kind = Const;
    f.value = std::move(v);
    return f;
  }
};

struct InferRegisterArraysPass
    : public arc::impl::InferRegisterArraysBase<InferRegisterArraysPass> {
  using InferRegisterArraysBase::InferRegisterArraysBase;
  void runOnOperation() override;
  void runOnModule(hw::HWModuleOp module);
};

/// Builds the structures of the registers of one module.
struct StructureBuilder {
  DenseMap<Operation *, Value> decoderIndex; // decoder op -> X
  DenseMap<Operation *, APInt> decoderConst; // decoder op -> k
  std::deque<Node> nodes;
  std::map<SmallVector<uintptr_t, 6>, unsigned> ids;
  unsigned depth;

  explicit StructureBuilder(unsigned depth) : depth(depth) {}

  unsigned intern(SmallVector<uintptr_t, 6> key) {
    return ids.try_emplace(std::move(key), ids.size()).first->second;
  }

  /// The ops whose results only the root's cone uses (fanout-free cone).
  static void fanoutFreeCone(Value root, SmallPtrSetImpl<Operation *> &cone) {
    auto *rootOp = root.getDefiningOp();
    if (!rootOp || !isa<comb::CombDialect>(rootOp->getDialect()))
      return;
    cone.insert(rootOp);
    SmallVector<Operation *> worklist({rootOp});
    bool changed = true;
    while (changed) {
      changed = false;
      for (unsigned i = 0; i < worklist.size(); ++i) {
        for (auto operand : worklist[i]->getOperands()) {
          auto *op = operand.getDefiningOp();
          if (!op || cone.contains(op) ||
              !isa<comb::CombDialect>(op->getDialect()))
            continue;
          if (llvm::all_of(op->getUsers(),
                           [&](Operation *user) { return cone.contains(user); })) {
            cone.insert(op);
            worklist.push_back(op);
            changed = true;
          }
        }
      }
    }
  }

  /// The structure of `reg`'s next state; the constants its decoders compare
  /// against go to `consts`.
  Node *build(Reg reg, SmallVectorImpl<APInt> &consts) {
    SmallPtrSet<Operation *, 16> cone;
    fanoutFreeCone(reg.getNext(), cone);
    DenseMap<std::pair<Value, unsigned>, Node *> memo;
    std::function<Node *(Value, unsigned)> visit = [&](Value value,
                                                       unsigned level) -> Node * {
      auto key = std::make_pair(value, level);
      if (auto *node = memo.lookup(key))
        return node;
      auto &node = nodes.emplace_back();
      node.value = value;
      memo[key] = &node;
      auto *op = value.getDefiningOp();
      if (value == reg.getResult()) {
        node.kind = Node::Self;
        node.id = intern({0});
        return &node;
      }
      if (op && decoderIndex.count(op)) {
        node.kind = Node::Select;
        node.index = decoderIndex.lookup(op);
        node.id = intern(
            {1, reinterpret_cast<uintptr_t>(node.index.getAsOpaquePointer())});
        consts.push_back(decoderConst.lookup(op));
        return &node;
      }
      if (op && isa<hw::ConstantOp>(op)) {
        node.kind = Node::Leaf;
        node.id = intern(
            {2, reinterpret_cast<uintptr_t>(
                    cast<hw::ConstantOp>(op).getValueAttr().getAsOpaquePointer())});
        return &node;
      }
      bool inCone = op && cone.contains(op);
      if (!op || !isa<comb::CombDialect>(op->getDialect()) ||
          op->getNumResults() != 1 || op->getNumRegions() != 0 ||
          (!inCone && level >= depth)) {
        node.kind = Node::Leaf;
        node.id =
            intern({3, reinterpret_cast<uintptr_t>(value.getAsOpaquePointer())});
        return &node;
      }
      // Guard against combinational cycles while visiting the operands.
      node.kind = Node::Leaf;
      node.id =
          intern({3, reinterpret_cast<uintptr_t>(value.getAsOpaquePointer())});
      SmallVector<uintptr_t, 6> id;
      id.push_back(4);
      id.push_back(
          reinterpret_cast<uintptr_t>(op->getName().getAsOpaquePointer()));
      id.push_back(reinterpret_cast<uintptr_t>(
          op->getPropertiesAsAttribute().getAsOpaquePointer()));
      id.push_back(
          reinterpret_cast<uintptr_t>(value.getType().getAsOpaquePointer()));
      SmallVector<Node *, 3> operands;
      for (auto operand : op->getOperands()) {
        auto *child = visit(operand, level + (inCone ? 0 : 1));
        operands.push_back(child);
        id.push_back(child->id);
      }
      node.kind = Node::Op;
      node.operands = std::move(operands);
      node.id = intern(std::move(id));
      return &node;
    };
    return visit(reg.getNext(), 0);
  }
};

/// Evaluates a structure with every select false.
static Fold foldWithoutSelects(Node *node, DenseMap<Node *, Fold> &memo) {
  if (auto it = memo.find(node); it != memo.end())
    return it->second;
  memo[node] = Fold::unknown(); // cycles
  Fold result;
  switch (node->kind) {
  case Node::Self:
    result = Fold::self();
    break;
  case Node::Select:
    result = Fold::constant(APInt(1, 0));
    break;
  case Node::Leaf:
    if (auto c = node->value.getDefiningOp<hw::ConstantOp>())
      result = Fold::constant(c.getValue());
    break;
  case Node::Op: {
    auto *op = node->value.getDefiningOp();
    SmallVector<Fold> args;
    for (auto *operand : node->operands)
      args.push_back(foldWithoutSelects(operand, memo));
    unsigned width = node->value.getType().getIntOrFloatBitWidth();
    if (isa<comb::MuxOp>(op)) {
      if (args[0].kind == Fold::Const)
        result = args[0].value.isZero() ? args[2] : args[1];
      else if (args[1].kind == Fold::Self && args[2].kind == Fold::Self)
        result = Fold::self();
      break;
    }
    bool isAnd = isa<comb::AndOp>(op), isOr = isa<comb::OrOp>(op),
         isXor = isa<comb::XorOp>(op);
    if (!isAnd && !isOr && !isXor) {
      // Other ops fold only when all their operands are constants, which a
      // later canonicalization does as well; the check only needs the
      // logic around the old value.
      break;
    }
    APInt acc = isAnd ? APInt::getAllOnes(width) : APInt(width, 0);
    unsigned selfs = 0;
    bool unknown = false;
    for (auto &arg : args) {
      if (arg.kind == Fold::Const) {
        if (isAnd)
          acc &= arg.value;
        else if (isOr)
          acc |= arg.value;
        else
          acc ^= arg.value;
      } else if (arg.kind == Fold::Self) {
        ++selfs;
      } else {
        unknown = true;
      }
    }
    if (isAnd && acc.isZero())
      result = Fold::constant(acc);
    else if (isOr && acc.isAllOnes())
      result = Fold::constant(acc);
    else if (unknown)
      break;
    else if (selfs == 0)
      result = Fold::constant(acc);
    else if (isXor)
      result = (selfs % 2 == 1 && acc.isZero())
                   ? Fold::self()
                   : (selfs % 2 == 0 ? Fold::constant(acc) : Fold::unknown());
    else if ((isAnd && acc.isAllOnes()) || (isOr && acc.isZero()))
      result = Fold::self();
    break;
  }
  }
  memo[node] = result;
  return result;
}

/// Emits a copy of a word's next-state logic for one write port.
struct PortEmitter {
  OpBuilder &builder;
  Location loc;
  DenseMap<Value, Value> selectValue; // decoded signal -> select value
  Value oldValue;                     // the word's old value (or zero)
  const DenseMap<Value, Value> &replaced; // converted values -> their reads
  bool holdIsExact = false;
  DenseMap<Node *, Value> memo;
  DenseMap<Node *, bool> pureMemo;

  /// Whether a structure has neither the old value nor a select.
  bool isShared(Node *node) {
    if (auto it = pureMemo.find(node); it != pureMemo.end())
      return it->second;
    pureMemo[node] = true;
    bool result = node->kind != Node::Self && node->kind != Node::Select;
    for (auto *operand : node->operands)
      result &= isShared(operand);
    pureMemo[node] = result;
    return result;
  }

  Value emit(Node *node) {
    if (auto v = memo.lookup(node))
      return v;
    if (auto v = replaced.lookup(node->value); v && isShared(node))
      return memo[node] = v;
    Value result;
    switch (node->kind) {
    case Node::Self:
      result = oldValue;
      break;
    case Node::Select:
      result = selectValue.lookup(node->index);
      break;
    case Node::Leaf:
      result = node->value;
      break;
    case Node::Op: {
      auto *op = node->value.getDefiningOp();
      // With an exact hold condition, a write never takes a mux arm that is
      // the old value itself: the other arm is the data.
      if (holdIsExact && isa<comb::MuxOp>(op)) {
        if (node->operands[2]->kind == Node::Self) {
          result = emit(node->operands[1]);
          break;
        }
        if (node->operands[1]->kind == Node::Self) {
          result = emit(node->operands[2]);
          break;
        }
      }
      IRMapping mapping;
      for (auto [operand, child] : llvm::zip(op->getOperands(), node->operands))
        mapping.map(operand, emit(child));
      auto *clone = builder.clone(*op, mapping);
      clone->setDiscardableAttrs(DictionaryAttr::get(clone->getContext()));
      result = clone->getResult(0);
      break;
    }
    }
    memo[node] = result;
    return result;
  }
};

/// Whether a structure contains the old value.
static bool hasSelf(Node *node, DenseMap<Node *, bool> &memo) {
  if (auto it = memo.find(node); it != memo.end())
    return it->second;
  memo[node] = false;
  bool result = node->kind == Node::Self;
  if (node->kind == Node::Op)
    for (auto *operand : node->operands)
      result |= hasSelf(operand, memo);
  memo[node] = result;
  return result;
}

/// A condition under which the next state equals the old value, as an i1
/// value (null: never known to). `exact` is cleared when some op combines
/// the old value in a way the condition does not describe: then the data
/// must read the old value rather than use zero for it.
struct HoldBuilder {
  OpBuilder &builder;
  Location loc;
  PortEmitter &emitter;
  DenseMap<Node *, bool> selfMemo;
  bool exact = true;

  Value constant(bool v) {
    return hw::ConstantOp::create(builder, loc, builder.getI1Type(), v);
  }
  Value notOf(Value v) {
    return comb::XorOp::create(builder, loc, v, constant(true), true);
  }

  // Returns the hold condition, or a null value for "false".
  Value hold(Node *node) {
    if (!hasSelf(node, selfMemo))
      return {};
    if (node->kind == Node::Self)
      return constant(true);
    if (node->kind != Node::Op) {
      exact = false;
      return {};
    }
    auto *op = node->value.getDefiningOp();
    bool isI1 = node->value.getType().isInteger(1);
    if (isa<comb::MuxOp>(op)) {
      if (hasSelf(node->operands[0], selfMemo)) {
        exact = false;
        return {};
      }
      Value cond = emitter.emit(node->operands[0]);
      Value a = hold(node->operands[1]);
      Value b = hold(node->operands[2]);
      SmallVector<Value> terms;
      if (a)
        terms.push_back(comb::AndOp::create(builder, loc, cond, a, true));
      if (b)
        terms.push_back(comb::AndOp::create(builder, loc, notOf(cond), b, true));
      if (terms.empty())
        return {};
      if (terms.size() == 1)
        return terms[0];
      return comb::OrOp::create(builder, loc, terms, true);
    }
    if (isI1 && (isa<comb::AndOp>(op) || isa<comb::OrOp>(op))) {
      // and(xs..., e): equals e when all xs are 1, and is 0 (independent of
      // the old value) otherwise if e's own hold covers the rest; or dually.
      Node *selfOperand = nullptr;
      SmallVector<Value> others;
      for (auto *operand : node->operands) {
        if (hasSelf(operand, selfMemo)) {
          if (selfOperand) {
            exact = false;
            return {};
          }
          selfOperand = operand;
        } else {
          others.push_back(emitter.emit(operand));
        }
      }
      Value inner = hold(selfOperand);
      if (!inner)
        return {};
      Value passes;
      if (isa<comb::AndOp>(op))
        passes = others.empty() ? constant(true)
                                : comb::AndOp::create(builder, loc, others, true)
                                      .getResult();
      else
        passes = others.empty()
                     ? constant(true)
                     : notOf(comb::OrOp::create(builder, loc, others, true));
      return comb::AndOp::create(builder, loc, passes, inner, true);
    }
    exact = false;
    return {};
  }
};

} // namespace

void InferRegisterArraysPass::runOnOperation() {
  for (auto module : getOperation().getOps<hw::HWModuleOp>())
    runOnModule(module);
}

void InferRegisterArraysPass::runOnModule(hw::HWModuleOp module) {
  // Find the decoders: icmp eq X, k with at least minRows constants per X.
  llvm::MapVector<Value, SmallVector<comb::ICmpOp>> decodersOf;
  module.walk([&](comb::ICmpOp op) {
    if (op.getPredicate() != comb::ICmpPredicate::eq)
      return;
    Value x = op.getLhs(), c = op.getRhs();
    if (x.getDefiningOp<hw::ConstantOp>())
      std::swap(x, c);
    if (x.getDefiningOp<hw::ConstantOp>() || !c.getDefiningOp<hw::ConstantOp>())
      return;
    decodersOf[x].push_back(op);
  });
  StructureBuilder sb(depth);
  for (auto &[x, ops] : decodersOf) {
    DenseSet<APInt> distinct;
    for (auto op : ops) {
      auto c = op.getRhs().getDefiningOp<hw::ConstantOp>()
                   ? op.getRhs().getDefiningOp<hw::ConstantOp>()
                   : op.getLhs().getDefiningOp<hw::ConstantOp>();
      distinct.insert(c.getValue());
    }
    if (distinct.size() < minRows)
      continue;
    for (auto op : ops) {
      auto c = op.getRhs().getDefiningOp<hw::ConstantOp>()
                   ? op.getRhs().getDefiningOp<hw::ConstantOp>()
                   : op.getLhs().getDefiningOp<hw::ConstantOp>();
      sb.decoderIndex[op] = x;
      sb.decoderConst[op] = c.getValue();
    }
  }
  if (sb.decoderIndex.empty())
    return;

  // Build the structure of every candidate register's next state.
  llvm::MapVector<unsigned, SmallVector<Word>> fields;
  for (auto &op : *module.getBodyBlock()) {
    if (!isa<seq::FirRegOp, seq::CompRegOp>(op) || !Reg::isPlain(&op))
      continue;
    Reg reg(&op);
    if (!reg.getType().isSignlessInteger())
      continue;
    SmallVector<APInt> consts;
    Word word;
    word.reg = reg;
    word.root = sb.build(reg, consts);
    if (consts.empty())
      continue;
    // One constant per word: its row.
    bool oneRow = llvm::all_of(consts, [&](const APInt &c) {
      return c.getBitWidth() <= 64 && consts[0].getBitWidth() <= 64 &&
             c.getZExtValue() == consts[0].getZExtValue();
    });
    if (!oneRow || consts[0].getActiveBits() > 32)
      continue;
    word.row = consts[0].getZExtValue();
    fields[word.root->id].push_back(word);
  }

  OpBuilder builder(module.getContext());
  DenseMap<Value, Value> replaced;
  SmallVector<Reg> toErase;
  for (auto &[id, words] : fields) {
    if (words.size() < minRows)
      continue;
    // The words must be rows 0..N-1, once each, on one clock.
    uint64_t numWords = words.size();
    SmallVector<Reg> byRow(numWords);
    bool ok = true;
    for (auto &word : words) {
      if (word.row >= numWords || byRow[word.row] ||
          word.reg.getClk() != words[0].reg.getClk()) {
        ok = false;
        break;
      }
      byRow[word.row] = word.reg;
    }
    if (!ok) {
      ++numDeclined;
      continue;
    }
    // A word may change only when an index selects it.
    DenseMap<Node *, Fold> foldMemo;
    if (foldWithoutSelects(words[0].root, foldMemo).kind != Fold::Self) {
      ++numDeclined;
      continue;
    }

    // The ports: the decoded signals of the structure, in a fixed order.
    Node *root = words[0].root;
    llvm::SetVector<Value> indices;
    {
      SmallVector<Node *> worklist({root});
      DenseSet<Node *> seen;
      while (!worklist.empty()) {
        auto *node = worklist.pop_back_val();
        if (!seen.insert(node).second)
          continue;
        if (node->kind == Node::Select)
          indices.insert(node->index);
        for (auto *operand : node->operands)
          worklist.push_back(operand);
      }
    }
    // Indices compare in the widest index's width; the memory's addresses
    // have clog2(N) bits. A write port's enable excludes the index values
    // above the last word, which no decoder selects.
    unsigned memAddrWidth = std::max(1u, llvm::Log2_64_Ceil(numWords));
    unsigned cmpWidth = memAddrWidth;
    for (auto index : indices)
      cmpWidth = std::max(cmpWidth, index.getType().getIntOrFloatBitWidth());
    auto addrType = builder.getIntegerType(memAddrWidth);
    auto wordType = cast<IntegerType>(words[0].reg.getType());
    auto loc = words[0].reg.getLoc();
    // The memory goes first in the module, ahead of its ports.
    builder.setInsertionPointToStart(module.getBodyBlock());
    auto memType = seq::FirMemType::get(&getContext(), numWords,
                                        wordType.getWidth(), std::nullopt);
    // The memory takes its first word's name; `register_names` lists the
    // names of all its words, for tools that relate the two.
    StringAttr memName;
    if (auto name = byRow[0].getNameAttr(); name && !name.getValue().empty())
      memName = name;
    auto mem = seq::FirMemOp::create(
        builder, loc, memType, /*readLatency=*/0, /*writeLatency=*/1,
        seq::RUW::Undefined, seq::WUW::PortOrder, memName, hw::InnerSymAttr{},
        seq::FirMemInitAttr{}, StringAttr{}, Attribute{});
    SmallVector<Attribute> wordNames;
    for (auto reg : byRow)
      if (auto name = reg.getNameAttr())
        wordNames.push_back(name);
    if (wordNames.size() == numWords)
      mem->setAttr("register_names", builder.getArrayAttr(wordNames));
    Value clock = byRow[0].getClk();

    auto resize = [&](Value v, unsigned width) -> Value {
      unsigned w = v.getType().getIntOrFloatBitWidth();
      if (w == width)
        return v;
      if (w > width)
        return comb::ExtractOp::create(builder, loc, v, 0, width);
      auto zero = hw::ConstantOp::create(builder, loc,
                                         builder.getIntegerType(width - w), 0);
      return comb::ConcatOp::create(builder, loc, ValueRange{zero, v});
    };
    // Whether index values exist past the last word.
    auto hasPastEnd = [&](Value v) {
      unsigned w = v.getType().getIntOrFloatBitWidth();
      return w >= 64 || (uint64_t(1) << w) > numWords;
    };

    // One write port per decoded signal.
    for (auto index : indices) {
      builder.setInsertionPoint(byRow[0].op);
      Value wide = resize(index, cmpWidth);
      Value addr = resize(index, memAddrWidth);
      PortEmitter emitter{builder, loc, {}, {}, replaced, false, {}, {}};
      for (auto other : indices) {
        if (other == index)
          emitter.selectValue[other] =
              hw::ConstantOp::create(builder, loc, builder.getI1Type(), 1);
        else
          emitter.selectValue[other] =
              comb::ICmpOp::create(builder, loc, comb::ICmpPredicate::eq,
                                   resize(other, cmpWidth), wide, true);
      }
      // The hold condition first, with the old value as zero; if it does not
      // describe the logic exactly, the data reads the old value.
      auto zero = hw::ConstantOp::create(builder, loc, wordType, 0);
      emitter.oldValue = zero;
      HoldBuilder hb{builder, loc, emitter, {}, true};
      Value hold = hb.hold(root);
      emitter.memo.clear();
      if (hb.exact)
        emitter.holdIsExact = true;
      else
        emitter.oldValue =
            seq::FirMemReadOp::create(builder, loc, mem, addr, clock, Value{});
      Value data = emitter.emit(root);
      Value enable = hold ? hb.notOf(hold) : Value{};
      if (hasPastEnd(index)) {
        auto limit = hw::ConstantOp::create(
            builder, loc, index.getType(), numWords);
        Value inRange = comb::ICmpOp::create(
            builder, loc, comb::ICmpPredicate::ult, index, limit, true);
        enable = enable ? comb::AndOp::create(builder, loc, enable, inRange, true)
                              .getResult()
                        : inRange;
      }
      seq::FirMemWriteOp::create(builder, loc, mem, addr, clock, enable, data,
                                 Value{});
      ++numWritePorts;
    }

    // Mux trees that select words by the bits of an index read at it.
    DenseMap<Value, uint64_t> rowOf;
    for (auto [row, reg] : llvm::enumerate(byRow))
      rowOf[reg.getResult()] = row;
    auto selectBit = [&](comb::MuxOp mux) -> std::pair<Value, unsigned> {
      auto ext = mux.getCond().getDefiningOp<comb::ExtractOp>();
      if (!ext)
        return {};
      return {ext.getInput(), ext.getLowBit()};
    };
    SetVector<comb::MuxOp> roots;
    for (auto reg : byRow)
      for (auto *user : reg->getUsers()) {
        auto mux = dyn_cast<comb::MuxOp>(user);
        if (!mux || !selectBit(mux).first)
          continue;
        Value x = selectBit(mux).first;
        // Climb to the topmost mux selecting by bits of x.
        for (bool climbed = true; climbed;) {
          climbed = false;
          for (auto *parent : mux->getUsers()) {
            auto pm = dyn_cast<comb::MuxOp>(parent);
            if (pm && selectBit(pm).first == x && pm.getCond() != mux.getResult()) {
              mux = pm;
              climbed = true;
              break;
            }
          }
        }
        roots.insert(mux);
      }
    for (auto rootMux : roots) {
      Value x = selectBit(rootMux).first;
      unsigned w = x.getType().getIntOrFloatBitWidth();
      if (w > 12)
        continue;
      // The word each index value selects.
      bool valid = true;
      std::optional<uint64_t> pad;
      unsigned depthSeen = 0;
      for (uint64_t i = 0; i < (uint64_t(1) << w) && valid; ++i) {
        Value v = rootMux.getResult();
        unsigned levels = 0;
        while (auto mux = v.getDefiningOp<comb::MuxOp>()) {
          auto [sx, bit] = selectBit(mux);
          if (sx != x)
            break;
          v = ((i >> bit) & 1) ? mux.getTrueValue() : mux.getFalseValue();
          ++levels;
        }
        depthSeen = std::max(depthSeen, levels);
        auto it = rowOf.find(v);
        if (it == rowOf.end()) {
          valid = false;
          break;
        }
        if (i < numWords) {
          valid = it->second == i;
        } else {
          if (!pad)
            pad = it->second;
          valid = *pad == it->second;
        }
      }
      if (!valid || depthSeen < 2 || (uint64_t(1) << w) < numWords)
        continue;
      builder.setInsertionPoint(rootMux);
      Value addr = resize(x, memAddrWidth);
      if (pad) {
        auto limit = hw::ConstantOp::create(builder, loc, x.getType(), numWords);
        auto inRange = comb::ICmpOp::create(builder, loc, comb::ICmpPredicate::ult,
                                            x, limit, true);
        auto padAddr = hw::ConstantOp::create(builder, loc, addrType, *pad);
        addr = comb::MuxOp::create(builder, loc, inRange, addr, padAddr, true);
      }
      auto read =
          seq::FirMemReadOp::create(builder, loc, mem, addr, clock, Value{});
      rootMux.getResult().replaceAllUsesWith(read.getResult());
      replaced[rootMux.getResult()] = read.getResult();
      ++numReadTrees;
    }

    // Every other use reads its word at a constant address.
    for (auto [row, reg] : llvm::enumerate(byRow)) {
      builder.setInsertionPoint(reg.op);
      auto addr = hw::ConstantOp::create(builder, reg.getLoc(), addrType, row);
      auto read = seq::FirMemReadOp::create(builder, reg.getLoc(), mem, addr,
                                            clock, Value{});
      reg.getResult().replaceAllUsesWith(read.getResult());
      replaced[reg.getResult()] = read.getResult();
      toErase.push_back(reg);
    }
    numRegisters += numWords;
    ++numFields;
  }
  // The structures of later fields name these registers; erase them last.
  for (auto reg : toErase)
    reg.erase();
}
