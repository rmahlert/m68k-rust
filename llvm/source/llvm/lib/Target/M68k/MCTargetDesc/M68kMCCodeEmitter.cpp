//===-- M68kMCCodeEmitter.cpp - Convert M68k code emitter -------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains definitions for M68k code emitter.
///
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/M68kMCCodeEmitter.h"
#include "MCTargetDesc/M68kBaseInfo.h"
#include "MCTargetDesc/M68kFixupKinds.h"
#include "MCTargetDesc/M68kMCTargetDesc.h"

#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/EndianStream.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <type_traits>

using namespace llvm;

#define DEBUG_TYPE "m68k-mccodeemitter"

namespace {
class M68kMCCodeEmitter : public MCCodeEmitter {
  M68kMCCodeEmitter(const M68kMCCodeEmitter &) = delete;
  void operator=(const M68kMCCodeEmitter &) = delete;
  const MCInstrInfo &MCII;
  MCContext &Ctx;

  void getBinaryCodeForInstr(const MCInst &MI, SmallVectorImpl<MCFixup> &Fixups,
                             APInt &Inst, APInt &Scratch,
                             const MCSubtargetInfo &STI) const;

  void getMachineOpValue(const MCInst &MI, const MCOperand &Op,
                         unsigned InsertPos, APInt &Value,
                         SmallVectorImpl<MCFixup> &Fixups,
                         const MCSubtargetInfo &STI) const;

  template <unsigned Size>
  void encodeRelocImm(const MCInst &MI, unsigned OpIdx, unsigned InsertPos,
                      APInt &Value, SmallVectorImpl<MCFixup> &Fixups,
                      const MCSubtargetInfo &STI) const;

  template <unsigned Size, unsigned PCAdjustment = 0>
  void encodePCRelImm(const MCInst &MI, unsigned OpIdx, unsigned InsertPos,
                      APInt &Value, SmallVectorImpl<MCFixup> &Fixups,
                      const MCSubtargetInfo &STI) const;

  void encodeFPSYSSelect(const MCInst &MI, unsigned OpIdx, unsigned InsertPos,
                         APInt &Value, SmallVectorImpl<MCFixup> &Fixups,
                         const MCSubtargetInfo &STI) const;

  void encodeInverseMoveMask(const MCInst &MI, unsigned OpIdx,
                             unsigned InsertPos, APInt &Value,
                             SmallVectorImpl<MCFixup> &Fixups,
                             const MCSubtargetInfo &STI) const;

  void encodeScale(const MCInst &MI, unsigned OpIdx, unsigned InsertPos,
                   APInt &Value, SmallVectorImpl<MCFixup> &Fixups,
                   const MCSubtargetInfo &STI) const;

  void encodeIndexSuppress(const MCInst &MI, unsigned OpIdx, unsigned InsertPos,
                           APInt &Value, SmallVectorImpl<MCFixup> &Fixups,
                           const MCSubtargetInfo &STI) const;

  void checkDisplacement(const MCInst &MI, unsigned OpIdx, unsigned Bits,
                         int64_t Disp) const;

public:
  M68kMCCodeEmitter(const MCInstrInfo &mcii, MCContext &ctx)
      : MCII(mcii), Ctx(ctx) {}

  ~M68kMCCodeEmitter() override {}

  void encodeInstruction(const MCInst &MI, SmallVectorImpl<char> &CB,
                         SmallVectorImpl<MCFixup> &Fixups,
                         const MCSubtargetInfo &STI) const override;
};

} // end anonymous namespace

#include "M68kGenMCCodeEmitter.inc"

// Select the proper unsigned integer type from a bit size.
template <unsigned Size> struct select_uint_t {
  using type = typename std::conditional<
      Size == 8, uint8_t,
      typename std::conditional<
          Size == 16, uint16_t,
          typename std::conditional<Size == 32, uint32_t,
                                    uint64_t>::type>::type>::type;
};

// Figure out which byte we're at in big endian mode.
template <unsigned Size> static unsigned getBytePosition(unsigned BitPos) {
  if (Size % 16) {
    return static_cast<unsigned>(BitPos / 8 + ((BitPos & 0b1111) < 8 ? 1 : -1));
  } else {
    assert(!(BitPos & 0b1111) && "Not aligned to word boundary?");
    return BitPos / 8;
  }
}

static void addFixup(SmallVectorImpl<MCFixup> &Fixups, uint32_t Offset,
                     const MCExpr *Value, uint16_t Kind, bool PCRel = false) {
  Fixups.push_back(MCFixup::create(Offset, Value, Kind, PCRel));
}

// The displacement sub-operand of a (d16,An) or (d8,An,Xn) memory operand is
// immediately followed by its address register base sub-operand. Immediate
// data, absolute addresses and PC-relative operands do not match.
static bool isAddrRegDisplacement(const MCInstrDesc &Desc, unsigned OpIdx) {
  if (OpIdx + 1 >= Desc.getNumOperands())
    return false;
  const MCOperandInfo &Disp = Desc.operands()[OpIdx];
  const MCOperandInfo &Base = Desc.operands()[OpIdx + 1];
  return Disp.OperandType == MCOI::OPERAND_MEMORY && Disp.RegClass == -1 &&
         Base.OperandType == MCOI::OPERAND_MEMORY &&
         (Base.RegClass == M68k::AR32RegClassID ||
          Base.RegClass == M68k::AR32_TCRegClassID);
}

// A known displacement that does not fit its signed field would otherwise be
// truncated silently by the generated encoder, changing the address.
void M68kMCCodeEmitter::checkDisplacement(const MCInst &MI, unsigned OpIdx,
                                          unsigned Bits, int64_t Disp) const {
  if (isIntN(Bits, Disp))
    return;
  report_fatal_error(Twine("M68k ") + MCII.getName(MI.getOpcode()) +
                     ": displacement " + Twine(Disp) +
                     " (operand " + Twine(OpIdx) + ") exceeds signed d" +
                     Twine(Bits) + " range");
}

// We need special handlings for relocatable & pc-relative operands that are
// larger than a word.
// A M68k instruction is aligned by word (16 bits). That means, 32-bit
// (& 64-bit) immediate values are separated into hi & lo words and placed
// at lower & higher addresses, respectively. For immediate values that can
// be easily expressed in TG, we explicitly rotate the word ordering like
// this:
// ```
// (ascend (slice "$imm", 31, 16), (slice "$imm", 15, 0))
// ```
// For operands that call into encoder functions, we need to use the `swapWord`
// function to assure the correct word ordering on LE host. Note that
// M68kMCCodeEmitter does massage _byte_ ordering of the final encoded
// instruction but it assumes everything aligns on word boundaries. So things
// will go wrong if we don't take care of the _word_ ordering here.
template <unsigned Size>
void M68kMCCodeEmitter::encodeRelocImm(const MCInst &MI, unsigned OpIdx,
                                       unsigned InsertPos, APInt &Value,
                                       SmallVectorImpl<MCFixup> &Fixups,
                                       const MCSubtargetInfo &STI) const {
  using value_t = typename select_uint_t<Size>::type;
  const MCOperand &MCO = MI.getOperand(OpIdx);
  // Immediate data and absolute addresses keep their existing encoding; a
  // (d16,An) or (d8,An,Xn) displacement must fit its signed field.
  const bool IsDisp =
      Size <= 16 && isAddrRegDisplacement(MCII.get(MI.getOpcode()), OpIdx);
  if (MCO.isImm()) {
    if (IsDisp)
      checkDisplacement(MI, OpIdx, Size, MCO.getImm());
    Value |= M68k::swapWord<value_t>(static_cast<value_t>(MCO.getImm()));
  } else if (MCO.isExpr()) {
    const MCExpr *Expr = MCO.getExpr();

    // Absolute address
    int64_t Addr;
    if (Expr->evaluateAsAbsolute(Addr)) {
      if (IsDisp)
        checkDisplacement(MI, OpIdx, Size, Addr);
      Value |= M68k::swapWord<value_t>(static_cast<value_t>(Addr));
      return;
    }

    // Relocatable address
    unsigned InsertByte = getBytePosition<Size>(InsertPos);
    addFixup(Fixups, InsertByte, Expr, MCFixup::getDataKindForSize(Size / 8));
  }
}

template <unsigned Size, unsigned PCAdjustment>
void M68kMCCodeEmitter::encodePCRelImm(const MCInst &MI, unsigned OpIdx,
                                       unsigned InsertPos, APInt &Value,
                                       SmallVectorImpl<MCFixup> &Fixups,
                                       const MCSubtargetInfo &STI) const {
  const MCOperand &MCO = MI.getOperand(OpIdx);
  if (MCO.isImm()) {
    using value_t = typename select_uint_t<Size>::type;
    // A literal PC-relative displacement is signed, like the (d16,An) form.
    // (The asm parser already limits constant branch targets to this range.)
    if (Size <= 16)
      checkDisplacement(MI, OpIdx, Size, MCO.getImm());
    Value |= M68k::swapWord<value_t>(static_cast<value_t>(MCO.getImm()));
  } else if (MCO.isExpr()) {
    const MCExpr *Expr = MCO.getExpr();
    unsigned InsertByte = getBytePosition<Size>(InsertPos);

    // A full-extension PC base displacement starts two bytes after the
    // extension word used as the architectural PC. ELF subtracts the field
    // address P, so add that distance to A in S + A - P. A long branch's
    // displacement starts at its architectural PC and needs no adjustment.
    int LabelOffset = PCAdjustment;
    // Special handlings for sizes smaller than a word.
    if (Size < 16) {
      if (InsertPos < 16)
        // If the patch point is at the first word, PC is pointing at the
        // next word.
        LabelOffset = InsertByte - 2;
      else if (InsertByte % 2)
        // Otherwise the PC is pointing at the first byte of this word.
        // So we need to consider the offset between PC and the fixup byte.
        LabelOffset = 1;
    }
    if (LabelOffset)
      Expr = MCBinaryExpr::createAdd(
          Expr, MCConstantExpr::create(LabelOffset, Ctx), Ctx);

    addFixup(Fixups, InsertByte, Expr, MCFixup::getDataKindForSize(Size / 8),
             true);
  }
}

void M68kMCCodeEmitter::encodeFPSYSSelect(const MCInst &MI, unsigned OpIdx,
                                          unsigned InsertPos, APInt &Value,
                                          SmallVectorImpl<MCFixup> &Fixups,
                                          const MCSubtargetInfo &STI) const {
  MCRegister FPSysReg = MI.getOperand(OpIdx).getReg();
  switch (FPSysReg) {
  case M68k::FPC:
    Value = 0b100;
    break;
  case M68k::FPS:
    Value = 0b010;
    break;
  case M68k::FPIAR:
    Value = 0b001;
    break;
  default:
    llvm_unreachable("Unrecognized FPSYS register");
  }
}

void M68kMCCodeEmitter::encodeInverseMoveMask(
    const MCInst &MI, unsigned OpIdx, unsigned InsertPos, APInt &Value,
    SmallVectorImpl<MCFixup> &Fixups, const MCSubtargetInfo &STI) const {
  const MCOperand &Op = MI.getOperand(OpIdx);
  Value = llvm::reverseBits<uint16_t>((uint16_t)Op.getImm());
}

void M68kMCCodeEmitter::encodeScale(const MCInst &MI, unsigned OpIdx,
                                    unsigned InsertPos, APInt &Value,
                                    SmallVectorImpl<MCFixup> &Fixups,
                                    const MCSubtargetInfo &STI) const {
  const MCOperand &Op = MI.getOperand(OpIdx);
  int64_t ScaleImm = Op.getImm();
  assert(ScaleImm >= 1 && ScaleImm <= 8 && isPowerOf2_64(ScaleImm));
  Value.clearAllBits();
  Value |= Log2_64(ScaleImm);
}

void M68kMCCodeEmitter::encodeIndexSuppress(const MCInst &MI, unsigned OpIdx,
                                            unsigned InsertPos, APInt &Value,
                                            SmallVectorImpl<MCFixup> &Fixups,
                                            const MCSubtargetInfo &STI) const {
  // We suppress the index (i.e. IS = 1) if the index register is NoReg.
  const MCOperand &Op = MI.getOperand(OpIdx);
  MCRegister IndexReg = Op.getReg();
  // We use a special 5-bit "register" binary for index register: the [0, 3]
  // bits carry the actual index register encoding, while bit 4 goes to the
  // index suppress bit in the instruction.
  Value.setBitVal(/*Pos=*/4, !IndexReg.isValid());
}

void M68kMCCodeEmitter::getMachineOpValue(const MCInst &MI, const MCOperand &Op,
                                          unsigned InsertPos, APInt &Value,
                                          SmallVectorImpl<MCFixup> &Fixups,
                                          const MCSubtargetInfo &STI) const {
  // Register
  if (Op.isReg()) {
    MCRegister Reg = Op.getReg();
    // NoReg means that we're ignoring it.
    if (!Reg.isValid())
      return;
    const auto *RI = Ctx.getRegisterInfo();
    Value |= RI->getEncodingValue(Reg);
    // Setup the D/A bit
    if (M68kII::isAddressRegister(Reg))
      Value |= 0b1000;
  } else if (Op.isImm()) {
    // Immediate
    Value |= static_cast<uint64_t>(Op.getImm());
  } else if (Op.isExpr()) {
    // Absolute address
    int64_t Addr;
    if (!Op.getExpr()->evaluateAsAbsolute(Addr))
      report_fatal_error("Unsupported asm expression. Only absolute address "
                         "can be placed here.");
    Value |= static_cast<uint64_t>(Addr);
  } else {
    llvm_unreachable("Unsupported operand type");
  }
}

void M68kMCCodeEmitter::encodeInstruction(const MCInst &MI,
                                          SmallVectorImpl<char> &CB,
                                          SmallVectorImpl<MCFixup> &Fixups,
                                          const MCSubtargetInfo &STI) const {
  LLVM_DEBUG(dbgs() << "EncodeInstruction: " << MCII.getName(MI.getOpcode())
                    << "(" << MI.getOpcode() << ")\n");
  (void)MCII;

  // LINK's displacement goes through the generic operand path, which keeps
  // only the low 16 (LINK.W) or 32 (LINK.L) bits. A truncated LINK.W
  // displacement can move SP up instead of down.
  if (MI.getOpcode() == M68k::LINK16 || MI.getOpcode() == M68k::LINK32) {
    const MCOperand &Disp = MI.getOperand(1);
    int64_t Val = 0;
    bool Known = Disp.isImm();
    if (Known)
      Val = Disp.getImm();
    else if (Disp.isExpr())
      Known = Disp.getExpr()->evaluateAsAbsolute(Val);
    if (Known)
      checkDisplacement(MI, 1, MI.getOpcode() == M68k::LINK16 ? 16 : 32, Val);
  }

  // Try using the new method first.
  APInt EncodedInst(16, 0U);
  APInt Scratch(64, 0U); // One APInt word is enough.
  getBinaryCodeForInstr(MI, Fixups, EncodedInst, Scratch, STI);

  unsigned InstSize = EncodedInst.getBitWidth();
  for (unsigned i = 0; i != InstSize; i += 16)
    support::endian::write<uint16_t>(
        CB, static_cast<uint16_t>(EncodedInst.extractBitsAsZExtValue(16, i)),
        llvm::endianness::big);
}

MCCodeEmitter *llvm::createM68kMCCodeEmitter(const MCInstrInfo &MCII,
                                             MCContext &Ctx) {
  return new M68kMCCodeEmitter(MCII, Ctx);
}
