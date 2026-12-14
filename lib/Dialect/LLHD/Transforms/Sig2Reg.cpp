//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Promote LLHD signals and nets to SSA values.
//
//===----------------------------------------------------------------------===//

#include "circt/Dialect/Comb/CombOps.h"
#include "circt/Dialect/HW/HWOps.h"
#include "circt/Dialect/LLHD/LLHDOps.h"
#include "circt/Dialect/LLHD/LLHDPasses.h"
#include "circt/Dialect/SV/SVAttributes.h"
#include "circt/Dialect/Seq/SeqOps.h"
#include "circt/Dialect/Sim/SimOps.h"
#include "mlir/IR/Matchers.h"
#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "llhd-sig2reg"

namespace circt {
namespace llhd {
#define GEN_PASS_DEF_SIG2REGPASS
#include "circt/Dialect/LLHD/LLHDPasses.h.inc"
} // namespace llhd
} // namespace circt

using namespace mlir;
using namespace circt;
using namespace llhd;

/// Keep the SV attributes of a promoted signal or net, e.g. `(* ram_style *)`
/// or `(* use_dsp *)`, which would otherwise disappear with it: a register that
/// holds its value takes them over, and any other value is passed through a
/// wire of its name that carries them.
static Value keepAttributes(Operation *declOp, Value value,
                            OpBuilder &builder) {
  auto svAttrs = sv::getSVAttributes(declOp);
  if (!svAttrs || svAttrs.empty())
    return value;
  if (auto *defOp = value.getDefiningOp();
      defOp && isa<seq::FirRegOp, seq::CompRegOp>(defOp)) {
    sv::addSVAttributes(
        defOp, llvm::to_vector(svAttrs.getAsRange<sv::SVAttributeAttr>()));
    return value;
  }
  auto name = TypeSwitch<Operation *, StringAttr>(declOp)
                  .Case<llhd::SignalOp, llhd::NetOp>(
                      [](auto op) { return op.getNameAttr(); })
                  .Default([](auto) { return StringAttr(); });
  auto wire = hw::WireOp::create(builder, declOp->getLoc(), value, name);
  sv::setSVAttributes(wire, svAttrs);
  return wire;
}

/// Whether a drive takes effect immediately: a blocking `llhd.assign`, or an
/// `llhd.drv` without any delay.
static bool isImmediate(llhd::DriveLikeOp drive) {
  if (!drive.getTime())
    return true;
  auto timeOp = drive.getTime().getDefiningOp<llhd::ConstantTimeOp>();
  if (!timeOp)
    return false;
  auto time = timeOp.getValue();
  return time.getTime() == 0 && time.getDelta() == 0;
}

/// Promote a signal that has exactly one unconditional, immediate drive of its
/// whole value, and is otherwise only probed, either directly or through
/// static projections (array elements, struct fields, bit slices). Reads are
/// rebuilt from the driven value with the matching aggregate ops, keeping the
/// value's structure instead of flattening the signal into one bit vector.
static LogicalResult promoteSingleWholeDrive(llhd::SignalOp sigOp) {
  llhd::DriveLikeOp drive;
  SmallVector<std::pair<Operation *, SmallVector<Operation *>>> probes;
  SmallVector<Operation *> projections;
  SmallVector<std::pair<Value, SmallVector<Operation *>>> worklist;
  worklist.push_back({sigOp.getResult(), {}});
  while (!worklist.empty()) {
    auto [value, path] = worklist.pop_back_val();
    for (auto &use : value.getUses()) {
      auto *user = use.getOwner();
      if (user->getBlock() != sigOp->getBlock())
        return failure();
      if (auto driveOp = dyn_cast<llhd::DriveLikeOp>(user)) {
        if (use.getOperandNumber() != 0 || !path.empty() || drive ||
            driveOp.getEnable() || !isImmediate(driveOp))
          return failure();
        drive = driveOp;
        continue;
      }
      if (isa<llhd::ProbeOp>(user)) {
        probes.push_back({user, path});
        continue;
      }
      bool isStatic =
          TypeSwitch<Operation *, bool>(user)
              .Case<llhd::SigArrayGetOp>([](auto op) {
                return matchPattern(op.getIndex(), m_Constant());
              })
              .Case<llhd::SigExtractOp>([](auto op) {
                return matchPattern(op.getLowBit(), m_Constant());
              })
              .Case<llhd::SigStructExtractOp>([](auto) { return true; })
              .Default([](auto) { return false; });
      if (!isStatic)
        return failure();
      projections.push_back(user);
      auto subPath = path;
      subPath.push_back(user);
      worklist.push_back({user->getResult(0), subPath});
    }
  }
  if (!drive)
    return failure();

  // Rebuild every probed value from the driven value.
  OpBuilder sigBuilder(drive);
  Value driven = keepAttributes(sigOp, drive.getValue(), sigBuilder);
  // The value of each projection, built once for all the probes through it.
  DenseMap<Operation *, Value> projected;
  for (auto &[probe, path] : probes) {
    OpBuilder builder(probe);
    Value value = driven;
    for (auto *proj : path) {
      if (auto known = projected.lookup(proj)) {
        value = known;
        continue;
      }
      auto loc = proj->getLoc();
      if (auto op = dyn_cast<llhd::SigArrayGetOp>(proj)) {
        value = builder.createOrFold<hw::ArrayGetOp>(loc, value, op.getIndex());
      } else if (auto op = dyn_cast<llhd::SigStructExtractOp>(proj)) {
        value = builder.createOrFold<hw::StructExtractOp>(loc, value,
                                                          op.getFieldAttr());
      } else {
        auto ext = cast<llhd::SigExtractOp>(proj);
        IntegerAttr low;
        matchPattern(ext.getLowBit(), m_Constant(&low));
        auto width = hw::getBitWidth(
            cast<llhd::RefType>(ext.getResult().getType()).getNestedType());
        value = builder.createOrFold<comb::ExtractOp>(
            loc, builder.getIntegerType(width), value,
            low.getValue().getZExtValue());
      }
      projected[proj] = value;
    }
    probe->getResult(0).replaceAllUsesWith(value);
    probe->erase();
  }
  drive.erase();
  for (auto *op : llvm::reverse(projections))
    op->erase();
  sigOp.erase();
  return success();
}

/// The bits of a constant integer or aggregate value, as an integer attribute
/// of its width, or null if the value is not a constant.
static IntegerAttr getConstantBits(Value value) {
  Attribute attr;
  if (!matchPattern(value, m_Constant(&attr)))
    return {};
  if (auto intAttr = dyn_cast<IntegerAttr>(attr))
    return intAttr;
  APInt bits;
  auto fields = dyn_cast<ArrayAttr>(attr);
  if (!fields ||
      failed(hw::aggregateAttrToAPInt(value.getType(), fields, bits)))
    return {};
  return IntegerAttr::get(
      IntegerType::get(value.getContext(), bits.getBitWidth()), bits);
}

/// The `$readmemh`/`$readmemb` an `initial` block loads a whole signal with:
/// a process that runs once and yields the contents loaded from a file into
/// the signal as it starts out. Null if `value` is not such a load.
static sim::SVReadMemOp getInitialFileLoad(Value value, llhd::SignalOp sigOp) {
  auto result = dyn_cast<OpResult>(value);
  auto process =
      result ? dyn_cast<llhd::ProcessOp>(result.getOwner()) : llhd::ProcessOp{};
  if (!process || !process.getBody().hasOneBlock())
    return {};
  auto halt = dyn_cast<llhd::HaltOp>(process.getBody().front().getTerminator());
  if (!halt)
    return {};
  auto load = halt.getYieldOperands()[result.getResultNumber()]
                  .getDefiningOp<sim::SVReadMemOp>();
  // The whole file, without start or finish address or slice, loaded into a
  // memory of one dimension, which addresses its elements.
  if (!load || load.getStartAddr() || load.getFinishAddr() ||
      load.getSliceLeft() || load.getSliceRight() || load.getEnumValues() ||
      load.getDimDescending().size() != 1 ||
      !load.getFilename().getDefiningOp<sim::StringConstantOp>())
    return {};
  // The load starts from the signal as it starts out.
  auto probe = load.getMemory().getDefiningOp<llhd::ProbeOp>();
  if (!probe || probe.getSignal() != sigOp.getResult() ||
      probe->getBlock() != sigOp->getBlock())
    return {};
  return load;
}

/// Fold the value a signal starts out with into the register that drives it.
/// A register drives the signal, and an `initial` block drives it once with
/// its first value: a constant, which becomes the register's preset, or the
/// contents of a file, which the register array records to be loaded from.
/// Without the second drive, the register holds the signal on its own.
static LogicalResult foldInitialDrive(llhd::SignalOp sigOp) {
  // Two drives of the whole signal, and no drive of a part of it.
  SmallVector<llhd::DriveLikeOp, 2> drives;
  SmallVector<Value> worklist{sigOp.getResult()};
  while (!worklist.empty()) {
    auto value = worklist.pop_back_val();
    for (auto &use : value.getUses()) {
      auto *user = use.getOwner();
      if (auto drive = dyn_cast<llhd::DriveLikeOp>(user)) {
        if (value != sigOp.getResult() || use.getOperandNumber() != 0 ||
            drive.getEnable() || drive->getBlock() != sigOp->getBlock())
          return failure();
        drives.push_back(drive);
      } else if (!isa<llhd::ProbeOp>(user)) {
        for (auto result : user->getResults())
          if (isa<llhd::RefType>(result.getType()))
            worklist.push_back(result);
      }
    }
  }
  if (drives.size() != 2)
    return failure();

  // Both drives take effect immediately, at the start for the initial one.
  auto regDrive = drives[0], initDrive = drives[1];
  if (!regDrive.getValue().getDefiningOp<seq::FirRegOp>())
    std::swap(regDrive, initDrive);
  auto reg = regDrive.getValue().getDefiningOp<seq::FirRegOp>();
  if (!reg || !isImmediate(regDrive) || !isImmediate(initDrive))
    return failure();

  // An integer register's preset comes from Deseq (`inferRegisterPreset`),
  // which sees the same constant drive; an aggregate's only from here.
  auto bits = isa<IntegerType>(reg.getType())
                  ? IntegerAttr()
                  : getConstantBits(initDrive.getValue());
  if (bits) {
    LLVM_DEBUG(llvm::dbgs()
               << "  - Folding the initial value into " << reg << "\n");
    reg.setPresetAttr(bits);
    initDrive.erase();
    return success();
  }

  auto load = getInitialFileLoad(initDrive.getValue(), sigOp);
  auto arrayType = hw::type_dyn_cast<hw::ArrayType>(reg.getType());
  if (!load || !arrayType)
    return failure();
  LLVM_DEBUG(llvm::dbgs() << "  - Folding the initial file load into " << reg
                          << "\n");
  auto filename = load.getFilename().getDefiningOp<sim::StringConstantOp>();
  reg->setAttr(seq::getRegFileInitAttrName(),
               seq::FirMemInitAttr::get(reg.getContext(),
                                        filename.getLiteralAttr(),
                                        load.getIsBinary(),
                                        /*isInline=*/true));
  // A file loads a memory from its lowest address up. The first element of an
  // array is its right bound, the highest address of an ascending range.
  if (!load.getDimDescending()[0])
    reg->setAttr(seq::getRegFileInitReversedAttrName(),
                 UnitAttr::get(reg.getContext()));
  // The process goes once it loads nothing else and does nothing besides.
  auto process =
      cast<llhd::ProcessOp>(cast<OpResult>(initDrive.getValue()).getOwner());
  initDrive.erase();
  if (process->use_empty() &&
      llvm::all_of(process.getBody().front(), [](Operation &op) {
        return isa<sim::SVReadMemOp, llhd::HaltOp>(op) || isPure(&op);
      })) {
    process.erase();
    if (filename->use_empty())
      filename.erase();
  }
  return success();
}


namespace {
struct Sig2RegPass : public llhd::impl::Sig2RegPassBase<Sig2RegPass> {
  void runOnOperation() override;
  bool promote(Operation *op);
  SmallVector<Operation *> signalsToErase;
};
} // namespace

void Sig2RegPass::runOnOperation() {
  LLVM_DEBUG(llvm::dbgs() << "Promoting signals to values in "
                          << getOperation().getModuleName() << "\n");
  // The promoters erase the users of a signal (probes, drives, projections),
  // which may follow it in the block, so collect the signals and nets first.
  SmallVector<Operation *> candidates;
  for (auto &op : getOperation().getOps())
    if (isa<SignalOp, NetOp>(op))
      candidates.push_back(&op);
  for (auto *op : candidates) {
    // A register array or aggregate preset an `initial` block fills is folded
    // into the register first; then a signal with a single whole-value drive,
    // whose probes may go through static projections, is rebuilt from the
    // driven value; anything else, and every net, goes to the plain promoter.
    if (auto sigOp = dyn_cast<SignalOp>(op)) {
      (void)foldInitialDrive(sigOp);
      if (succeeded(promoteSingleWholeDrive(sigOp))) {
        ++numPromoted;
        continue;
      }
    }
    (void)promote(op);
  }
  for (auto *op : signalsToErase)
    op->erase();
  signalsToErase.clear();
}

bool Sig2RegPass::promote(Operation *op) {
  auto signalOp = dyn_cast<SignalOp>(op);
  auto netOp = dyn_cast<NetOp>(op);

  // Not all net kinds are safe to promote with a single driver
  if (netOp) {
    switch (netOp.getKind()) {
    case NetKind::Tri:
    case NetKind::TriAnd:
    case NetKind::TriOr:
    case NetKind::UWire:
    case NetKind::Wire:
    case NetKind::WAnd:
    case NetKind::WOr:
      break;
    default:
      // Other kinds resolve a high-impedance drive to a pull or a held value,
      // which the driven value alone would lose; undriven, such a net holds
      // what its kind gives it.
      if (llvm::any_of(op->getUsers(),
                       [](Operation *user) { return isa<DriveLikeOp>(user); })) {
        LLVM_DEBUG(llvm::dbgs()
                   << "- Skipping " << *op << " (unsupported net kind)\n");
        ++numSkipped;
        return false;
      }
    }
  }

  // Find the single drive, and check if there are any probes or multiple drives
  // of this signal. Bail on unknown users.
  DriveLikeOp drive;
  bool multipleDrives = false;
  bool anyProbe = false;
  for (auto *user : op->getUsers()) {
    if (isa<ProbeLikeOp>(user)) {
      anyProbe = true;
      continue;
    }

    if (auto driveOp = dyn_cast<DriveLikeOp>(user)) {
      if (driveOp->getBlock() != op->getBlock()) {
        LLVM_DEBUG(llvm::dbgs() << "- Skipping " << *op
                                << " (driven from different block)\n");
        ++numSkipped;
        return false;
      }
      if (drive)
        multipleDrives = true;
      drive = driveOp;
      continue;
    }

    // Unknown user.
    LLVM_DEBUG(llvm::dbgs() << "- Skipping " << *op << " (unsupported user "
                            << user->getName() << ")\n");
    ++numSkipped;
    return false;
  }

  // Remove unprobed signals.
  if (!anyProbe) {
    LLVM_DEBUG(llvm::dbgs() << "- Removing unprobed " << *op << "\n");
    ++numUnused;
    SmallPtrSet<Operation *, 8> erased;
    for (auto *user : llvm::make_early_inc_range(op->getUsers()))
      if (erased.insert(user).second)
        user->erase();
    signalsToErase.push_back(op);
    return true;
  }

  // If there are multiple drives, we cannot come up with a clean replacement
  // value.
  if (multipleDrives) {
    LLVM_DEBUG(llvm::dbgs() << "- Skipping " << *op << " (multiple drives)\n");
    ++numSkipped;
    return false;
  }

  // We can't promote conditional drives.
  if (drive && drive.getEnable()) {
    LLVM_DEBUG(llvm::dbgs()
               << "- Skipping " << *op << " (conditional drive)\n");
    ++numSkipped;
    return false;
  }

  // Determine the value to replace the signal with.
  Value value;
  if (drive) {
    value = drive.getValue();
    if (drive.getTime()) {
      if (signalOp && signalOp.getInit()) {
        LLVM_DEBUG(llvm::dbgs()
                   << "- Skipping " << *op
                   << " (delayed drive to signal with initializer)\n");
        ++numSkipped;
        return false;
      }
      OpBuilder builder(drive);
      value = DelayOp::create(builder, drive.getLoc(), value, drive.getTime());
    }
  } else {
    // An undriven net holds what its kind gives it.
    if (signalOp) {
      value = signalOp.getInit();
    } else {
      OpBuilder builder(op);
      value = netOp.createUndrivenValue(builder);
    }
    if (!value) {
      LLVM_DEBUG(llvm::dbgs() << "- Skipping " << *op
                              << " (undriven with no initializer)\n");
      ++numSkipped;
      return false;
    }

    // The signal captures its initial value once. Only a constant initializer
    // is guaranteed to equal the signal's value at all times.
    if (!matchPattern(value, m_Constant())) {
      LLVM_DEBUG(llvm::dbgs() << "- Skipping " << *op
                              << " (undriven with non-constant initializer)\n");
      ++numSkipped;
      return false;
    }
  }

  // Replace all probes with this value, and remove all users, which are only
  // probes and drives at this point.
  LLVM_DEBUG({
    llvm::dbgs() << "- Replacing " << *op << " with ";
    value.printAsOperand(llvm::dbgs(), OpPrintingFlags());
    llvm::dbgs() << "\n";
  });
  {
    OpBuilder builder(op);
    if (auto *defOp = value.getDefiningOp();
        defOp && defOp->getBlock() == op->getBlock() &&
        op->isBeforeInBlock(defOp))
      builder.setInsertionPointAfter(defOp);
    value = keepAttributes(op, value, builder);
  }
  SmallPtrSet<Operation *, 8> erased;
  for (auto *user : llvm::make_early_inc_range(op->getUsers())) {
    if (isa<ProbeLikeOp>(user))
      user->getResult(0).replaceAllUsesWith(value);
    if (erased.insert(user).second)
      user->erase();
  }
  signalsToErase.push_back(op);
  ++numPromoted;
  return true;
}
