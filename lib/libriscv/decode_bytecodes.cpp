#include "machine.hpp"

#include "instruction_list.hpp"
#include "internal_common.hpp"
#include "threaded_bytecodes.hpp"
#include "dyncall.hpp"
#include "rv32i_instr.hpp"
#include "rvfd.hpp"
#ifdef RISCV_EXT_COMPRESSED
#include "rvc.hpp"
#endif
#ifdef RISCV_EXT_VECTOR
#include "rvv.hpp"
#endif

namespace riscv {

template <int W>
size_t CPU<W>::computed_index_for(rv32i_instruction instr) noexcept
{
#ifdef RISCV_EXT_COMPRESSED
	if (instr.length() == 2)
	{
		// RISC-V Compressed Extension
		const rv32c_instruction ci{instr};
		#define CI_CODE(x, y) ((x << 13) | (y))
		switch (ci.opcode())
		{
			case CI_CODE(0b000, 0b00):
				// if all bits are zero, it's an illegal instruction
				// C.ADDI4SPN is valid only when nzuimm != 0; the code
				// points with nzuimm = 0 are reserved (insn:c-addi4spn_rsv).
				if (ci.whole != 0x0 && ci.CIW.offset() != 0) {
					return RV32C_BC_ADDI; // C.ADDI4SPN
				}
				return RV32I_BC_INVALID;
			case CI_CODE(0b001, 0b00):
			case CI_CODE(0b010, 0b00):
			case CI_CODE(0b011, 0b00): {
				if (ci.CL.funct3 == 0x1) {
					if constexpr (W <= 8) {
						return RV32C_BC_FLD; // C.FLD
					}
					return RV32C_BC_FUNCTION; // C.LQ
				}
				else if (ci.CL.funct3 == 0x2) {
					return RV32C_BC_LDW; // C.LW
				}
				else if (ci.CL.funct3 == 0x3) {
					if constexpr (sizeof(address_t) == 8) {
						return RV32C_BC_LDD; // C.LD
					} else if constexpr (W == 4) {
						return RV32C_BC_FLW; // C.FLW
					} else {
						return RV32C_BC_FUNCTION;
					}
				}
				return RV32C_BC_FUNCTION; // C.UNIMP
			}
			// RESERVED: 0b100, 0b00
			case CI_CODE(0b101, 0b00):
			case CI_CODE(0b110, 0b00):
			case CI_CODE(0b111, 0b00): {
				switch (ci.CS.funct3) {
				case 4:
					return RV32C_BC_FUNCTION; // C.UNIMP
				case 5:
					if constexpr (W <= 8) {
						return RV32C_BC_FSD; // C.FSD
					}
					return RV32C_BC_FUNCTION; // C.SQ
				case 6:
					return RV32C_BC_STW; // C.SW
				case 7: // C.SD / C.FSW
					if constexpr (sizeof(address_t) == 8) {
						return RV32C_BC_STD; // C.SD
					} else if constexpr (W == 4) {
						return RV32C_BC_FSW; // C.FSW
					} else {
						return RV32C_BC_FUNCTION;
					}
				}
				return RV32C_BC_FUNCTION; // C.UNIMP?
			}
			case CI_CODE(0b000, 0b01):
				if (ci.CI.rd != 0) {
					return RV32C_BC_ADDI; // C.ADDI
				}
				return RV32C_BC_FUNCTION; // C.NOP
			case CI_CODE(0b010, 0b01):
				if (ci.CI.rd != 0) {
					return RV32C_BC_LI; // C.LI
				}
				return RV32C_BC_FUNCTION; // C.NOP
			case CI_CODE(0b011, 0b01):
				if (ci.CI.rd == 2) {
					// C.ADDI16SP is valid only when nzimm != 0
					// (insn:c-addi16sp_rsv).
					if (ci.CI16.signed_imm() != 0) {
						return RV32C_BC_ADDI; // C.ADDI16SP
					}
				}
				else if (ci.CI.rd != 0) {
					// C.LUI is valid only when rd != x2 and imm != 0
					// (insn:c-lui_rsv).
					if (ci.CI.upper_imm() != 0) {
						return RV32C_BC_LUI; // C.LUI
					}
					if ((ci.CI.rd & 1) != 0 && ci.CI.rd < 16) {
						return RV32C_BC_FUNCTION; // C.MOP.n
					}
				}
				else if (ci.CI.rd == 0 && ci.CI.upper_imm() != 0) {
					return RV32C_BC_FUNCTION; // C.LUI hint
				}
				return RV32C_BC_FUNCTION; // ILLEGAL
			case CI_CODE(0b001, 0b01):
				if constexpr (W >= 8) {
					// C.ADDIW is valid only when rd != x0
					// (insn:c-addiw_rsv); rd = x0 is reserved.
					if (ci.CI.rd != 0) {
						return RV32C_BC_JAL_ADDIW; // C.ADDIW
					}
					return RV32I_BC_INVALID;
				} else {
					return RV32C_BC_JAL_ADDIW; // C.JAL
				}
			case CI_CODE(0b101, 0b01): // C.JMP
				return RV32C_BC_JMP;
			case CI_CODE(0b110, 0b01): // C.BEQZ
				return RV32C_BC_BEQZ;
			case CI_CODE(0b111, 0b01): // C.BNEZ
				return RV32C_BC_BNEZ;
			// Quadrant 2
			case CI_CODE(0b000, 0b10):
			case CI_CODE(0b001, 0b10):
			case CI_CODE(0b010, 0b10):
			case CI_CODE(0b011, 0b10): {
				if (ci.CI.funct3 == 0x0 && ci.CI.rd != 0) {
					return RV32C_BC_SLLI; // C.SLLI
				}
				else if (ci.CI2.funct3 == 0x1) {
					if constexpr (W <= 8) {
						return RV32C_BC_FLD; // C.FLDSP
					}
					return RV32C_BC_FUNCTION; // C.LQSP
				}
				else if (ci.CI2.funct3 == 0x2 && ci.CI2.rd != 0) {
					return RV32C_BC_LDW; // C.LWSP
				}
				else if (ci.CI2.funct3 == 0x3) {
					if constexpr (sizeof(address_t) == 8) {
						if (ci.CI2.rd != 0) {
							return RV32C_BC_LDD; // C.LDSP
						}
					} else if constexpr (W == 4) {
						return RV32C_BC_FLW; // C.FLWSP
					} else {
						return RV32C_BC_FUNCTION;
					}
				}
				else if (ci.CI.rd == 0) {
					return RV32C_BC_FUNCTION; // C.HINT
				}
				return RV32C_BC_FUNCTION; // C.UNIMP?
			}
			case CI_CODE(0b100, 0b01): { // C1 ALU OPS
				switch (ci.CA.funct6 & 0x3)
				{
				case 0x0:
					return RV32C_BC_SRLI; // C.SRLI
				case 0x1:
					return RV32C_BC_SRAI; // C.SRAI
				case 0x2:
					return RV32C_BC_ANDI; // C.ANDI
				case 0x3: // More ALU ops
					switch (ci.CA.funct2 | (ci.CA.funct6 & 0x4))
					{
					case 0x0:
						return RV32C_BC_SUB; // C.SUB
					case 0x1:
						return RV32C_BC_XOR; // C.XOR
					case 0x2:
						return RV32C_BC_OR; // C.OR
					case 0x3:
						return RV32C_BC_AND; // C.AND
					case 0x4:
						if constexpr (W == 8) {
							return RV32C_BC_SUBW; // C.SUBW
						}
						return RV32C_BC_FUNCTION;
					case 0x5:
						if constexpr (W == 8) {
							return RV32C_BC_ADDW; // C.ADDW
						}
						return RV32C_BC_FUNCTION;
					default:
						return RV32C_BC_FUNCTION;
					}
				default:
					return RV32C_BC_FUNCTION;
				}
			}
			case CI_CODE(0b100, 0b10): {
				const bool topbit = ci.whole & (1 << 12);
				if (!topbit && ci.CR.rd != 0 && ci.CR.rs2 == 0)
				{
					return RV32C_BC_JR; // C.JR rd
				}
				else if (topbit && ci.CR.rd != 0 && ci.CR.rs2 == 0)
				{
					return RV32C_BC_JALR; // C.JALR ra, rd+0
				}
				else if (!topbit && ci.CR.rd != 0 && ci.CR.rs2 != 0)
				{	// MV rd, rs2
					return RV32C_BC_MV; // C.MV
				}
				else if (ci.CR.rd != 0)
				{	// ADD rd, rd + rs2
					return RV32C_BC_ADD; // C.ADD
				}
				else if (topbit && ci.CR.rd == 0 && ci.CR.rs2 == 0)
				{	// EBREAK
					return RV32C_BC_FUNCTION; // C.EBREAK
				}
				return RV32C_BC_FUNCTION; // C.UNIMP?
			}
			case CI_CODE(0b101, 0b10):
			case CI_CODE(0b110, 0b10):
			case CI_CODE(0b111, 0b10): {
				if (ci.CSS.funct3 == 5) {
					if constexpr (W <= 8) {
						return RV32C_BC_FSD; // FSDSP
					}
					return RV32C_BC_FUNCTION; // SQSP
				}
				else if (ci.CSS.funct3 == 6) {
					return RV32C_BC_STW; // SWSP
				}
				else if (ci.CSS.funct3 == 7) {
					if constexpr (W == 8) {
						return RV32C_BC_STD; // SDSP
					} else if constexpr (W == 4) {
						return RV32C_BC_FSW; // FSWSP
					} else {
						return RV32C_BC_FUNCTION;
					}
				}
				return RV32C_BC_FUNCTION; // C.UNIMP?
			}
			default:
				return RV32C_BC_FUNCTION;
		}
	}
#endif

	switch (instr.opcode())
	{
		case RV32I_LOAD:
			// XXX: Support dummy loads
			if (instr.Itype.rd == 0)
				return RV32I_BC_FUNCTION;
			switch (instr.Itype.funct3) {
			case 0x0: // LD.B
				return RV32I_BC_LDB;
			case 0x1: // LD.H
				return RV32I_BC_LDH;
			case 0x2: // LD.W
				return RV32I_BC_LDW;
#ifdef RISCV_64I
			case 0x3:
				if constexpr (W >= 8) {
					return RV32I_BC_LDD;
				}
				return RV32I_BC_INVALID;
#endif
			case 0x4: // LD.BU
				return RV32I_BC_LDBU;
			case 0x5: // LD.HU
				return RV32I_BC_LDHU;
#ifdef RISCV_64I
			case 0x6: // LD.WU
				if constexpr (W >= 8) {
					return RV32I_BC_LDWU;
				}
				return RV32I_BC_INVALID;
#endif
			default:
				return RV32I_BC_INVALID;
			}
		case RV32I_STORE:
			switch (instr.Stype.funct3)
			{
			case 0x0: // SD.B
				return RV32I_BC_STB;
			case 0x1: // SD.H
				return RV32I_BC_STH;
			case 0x2: // SD.W
				return RV32I_BC_STW;
#ifdef RISCV_64I
			case 0x3:
				if constexpr (W >= 8) {
					return RV32I_BC_STD;
				}
				return RV32I_BC_INVALID;
#endif
			default:
				return RV32I_BC_INVALID;
			}
		case RV32I_BRANCH:
			switch (instr.Btype.funct3) {
			case 0x0: // BEQ
				return RV32I_BC_BEQ;
			case 0x1: // BNE
				return RV32I_BC_BNE;
			case 0x4: // BLT
				return RV32I_BC_BLT;
			case 0x5: // BGE
				return RV32I_BC_BGE;
			case 0x6: // BLTU
				return RV32I_BC_BLTU;
			case 0x7: // BGEU
				return RV32I_BC_BGEU;
			default:
				return RV32I_BC_INVALID;
			}
		case RV32I_LUI:
			if (instr.Utype.rd == 0)
				return RV32I_BC_FUNCTION;
			return RV32I_BC_LUI;
		case RV32I_AUIPC:
			if (instr.Utype.rd == 0)
				return RV32I_BC_FUNCTION;
			return RV32I_BC_AUIPC;
		case RV32I_JAL:
			return RV32I_BC_JAL;
		case RV32I_JALR:
			return RV32I_BC_JALR;
		case RV32I_OP_IMM:
			if (instr.Itype.rd == 0)
				return RV32I_BC_FUNCTION;
			switch (instr.Itype.funct3)
			{
			case 0x0:
				if (instr.Itype.rs1 == 0)
					return RV32I_BC_LI;
				else if (instr.Itype.signed_imm() == 0)
					return RV32I_BC_MV;
				else
					return RV32I_BC_ADDI;
			case 0x1: // SLLI, ...
				if (instr.Itype.high_bits() == 0x0 && (W != 4 || (instr.Itype.imm & 0x20) == 0))
					return RV32I_BC_SLLI;
				else if (instr.Itype.imm == 0b011000000100) // SEXT.B
					return RV32I_BC_SEXT_B;
				else if (instr.Itype.imm == 0b011000000101) // SEXT.H
					return RV32I_BC_SEXT_H;
				else if (instr.Itype.high_bits() == 0x280 && (W != 4 || (instr.Itype.imm & 0x20) == 0)) // BSETI
					return RV32I_BC_BSETI;
				else
					return RV32I_BC_FUNCTION;
			case 0x2: // SLTI
				return RV32I_BC_SLTI;
			case 0x3: // SLTIU
				return RV32I_BC_SLTIU;
			case 0x4: // XORI
				return RV32I_BC_XORI;
			case 0x5:
				if (instr.Itype.high_bits() == 0x0 && (W != 4 || (instr.Itype.imm & 0x20) == 0))
					return RV32I_BC_SRLI;
				else if (instr.Itype.is_srai() && (W != 4 || (instr.Itype.imm & 0x20) == 0))
					return RV32I_BC_SRAI;
				else if (instr.Itype.high_bits() == 0x480 && (W != 4 || (instr.Itype.imm & 0x20) == 0)) // BEXTI
					return RV32I_BC_BEXTI;
				else if (extended_bytecodes && instr.Itype.is_rori() && (W != 4 || (instr.Itype.imm & 0x20) == 0))
					return RV32I_BC_RORI;
				else
					return RV32I_BC_FUNCTION;
			case 0x6:
				return RV32I_BC_ORI;
			case 0x7:
				return RV32I_BC_ANDI;
			default:
				return RV32I_BC_FUNCTION;
			}
		case RV32I_OP:
			if (instr.Itype.rd == 0)
				return RV32I_BC_FUNCTION;
			switch (instr.Rtype.jumptable_friendly_op())
			{
			case 0x0:
				return RV32I_BC_OP_ADD;
			case 0x200:
				return RV32I_BC_OP_SUB;
			case 0x1:
				return RV32I_BC_OP_SLL;
			case 0x2:
				return RV32I_BC_OP_SLT;
			case 0x3:
				return RV32I_BC_OP_SLTU;
			case 0x4:
				return RV32I_BC_OP_XOR;
			case 0x5:
				return RV32I_BC_OP_SRL;
			case 0x6:
				return RV32I_BC_OP_OR;
			case 0x7:
				return RV32I_BC_OP_AND;
			case 0x10:
				return RV32I_BC_OP_MUL;
			case 0x14:
				return RV32I_BC_OP_DIV;
			case 0x15:
				return RV32I_BC_OP_DIVU;
			case 0x16:
				return RV32I_BC_OP_REM;
			case 0x17:
				return RV32I_BC_OP_REMU;
			case 0x44: // ZEXT.H / PACK
				return (W == 4 && instr.Rtype.rs2 == 0) ? RV32I_BC_OP_ZEXT_H : RV32I_BC_FUNCTION;
			case 0x102:
				return RV32I_BC_OP_SH1ADD;
			case 0x104:
				return RV32I_BC_OP_SH2ADD;
			case 0x106:
				return RV32I_BC_OP_SH3ADD;
			case 0x205:
				return RV32I_BC_OP_SRA;
			case 0x54: // MIN
				return extended_bytecodes ? RV32I_BC_OP_MIN : RV32I_BC_FUNCTION;
			case 0x55: // MINU
				return extended_bytecodes ? RV32I_BC_OP_MINU : RV32I_BC_FUNCTION;
			case 0x56: // MAX
				return extended_bytecodes ? RV32I_BC_OP_MAX : RV32I_BC_FUNCTION;
			case 0x57: // MAXU
				return extended_bytecodes ? RV32I_BC_OP_MAXU : RV32I_BC_FUNCTION;
			case 0x207: // ANDN
				return extended_bytecodes ? RV32I_BC_OP_ANDN : RV32I_BC_FUNCTION;
			case 0x141: // BSET
			case 0x142: // BCLR
			case 0x143: // BINV
			case 0x204: // XNOR
			case 0x206: // ORN
			case 0x245: // BEXT
			case 0x301: // ROL
			case 0x305: // ROR
			default:
				return RV32I_BC_FUNCTION;
			}
#ifdef RISCV_64I
		case RV64I_OP32:
			if constexpr (W < 8)
				return RV32I_BC_INVALID;

			switch (instr.Rtype.jumptable_friendly_op())
			{
			case 0x0: // ADD.W
				return RV64I_BC_OP_ADDW;
			case 0x1: // SLL.W
				return extended_bytecodes ? RV64I_BC_OP_SLLW : RV32I_BC_FUNCTION;
			case 0x5: // SRL.W
				return extended_bytecodes ? RV64I_BC_OP_SRLW : RV32I_BC_FUNCTION;
			case 0x200: // SUB.W
				return RV64I_BC_OP_SUBW;
			case 0x10: // MUL.W
				return RV64I_BC_OP_MULW;
			case 0x40: // ADD.UW
				return RV64I_BC_OP_ADD_UW;
			case 0x102: // SH1ADD.UW
				return RV64I_BC_OP_SH1ADD_UW;
			case 0x104: // SH2ADD.UW
				return RV64I_BC_OP_SH2ADD_UW;
			case 0x44: // ZEXT.H / PACKW
				return (instr.Rtype.rs2 == 0) ? RV32I_BC_OP_ZEXT_H : RV32I_BC_FUNCTION;
			default:
				return RV32I_BC_FUNCTION;
			}
		case RV64I_OP_IMM32:
			if constexpr (W < 8)
				return RV32I_BC_INVALID;

			if (instr.Itype.rd == 0)
				return RV32I_BC_FUNCTION;
			switch (instr.Itype.funct3)
			{
			case 0x0:
				return RV64I_BC_ADDIW;
			case 0x1: // SLLIW
				if (instr.Itype.high_bits() == 0x000 && (instr.Itype.imm & 0x20) == 0) {
					return RV64I_BC_SLLIW;
				}
				return RV32I_BC_FUNCTION;
			case 0x5: // SRLIW / SRAIW
				if (instr.Itype.high_bits() == 0x000 && (instr.Itype.imm & 0x20) == 0) {
					return RV64I_BC_SRLIW;
				}
				if (instr.Itype.high_bits() == 0x400 && (instr.Itype.imm & 0x20) == 0) {
					return RV64I_BC_SRAIW;
				}
				if (extended_bytecodes && instr.Itype.high_bits() == 0x600 && (instr.Itype.imm & 0x20) == 0) {
					return RV64I_BC_RORIW;
				}
				return RV32I_BC_FUNCTION;
			}
			return RV32I_BC_FUNCTION;
#endif
		case RV32I_SYSTEM:
			if (LIKELY(instr.Itype.funct3 == 0))
			{
				if (instr.Itype.imm == 0) {
					return RV32I_BC_SYSCALL;
				}
				// WFI and STOP
				if (instr.Itype.imm == 0x105 || instr.Itype.imm == 0x7ff) {
					return RV32I_BC_STOP;
				}
			}
			return RV32I_BC_SYSTEM;
		case RV32I_FENCE:
			return RV32I_BC_FUNCTION;
		case RV32F_LOAD: {
			const rv32f_instruction fi{instr};
			switch (fi.Itype.funct3) {
			case 0x2: // FLW
				return RV32F_BC_FLW;
			case 0x3: // FLD
				return RV32F_BC_FLD;
			default:
				return RV32I_BC_FUNCTION;
			}
		}
		case RV32F_STORE: {
			const rv32f_instruction fi{instr};
			switch (fi.Itype.funct3) {
			case 0x2: // FSW
				return RV32F_BC_FSW;
			case 0x3: // FSD
				return RV32F_BC_FSD;
			default:
				return RV32I_BC_FUNCTION;
			}
		}
		case RV32F_FMADD:
			return RV32F_BC_FMADD;
		case RV32F_FMSUB:
		case RV32F_FNMSUB:
			// FCSR emulation and NaN-boxing need the instruction handlers
			if (extended_bytecodes && !fcsr_emulation && !nanboxing
				&& rv32f_instruction{instr}.R4type.funct2 < 2)
				return RV32F_BC_FMSUB;
			return RV32I_BC_FUNCTION;
		case RV32F_FNMADD:
			return RV32I_BC_FUNCTION;
		case RV32F_FPFUNC:
			if (rv32f_instruction{instr}.R4type.funct2 >= 2)
				return RV32I_BC_FUNCTION;
			switch (instr.fpfunc())
			{
				case 0b00000: // FADD
					return RV32F_BC_FADD;
				case 0b00001: // FSUB
					return RV32F_BC_FSUB;
				case 0b00010: // FMUL
					return RV32F_BC_FMUL;
				case 0b00011: // FDIV
					return RV32F_BC_FDIV;
				default:
					return RV32I_BC_FUNCTION;
				}
#ifdef RISCV_EXT_VECTOR
		case RV32V_OP:
			// All vector instructions go through the general instruction
			// handlers (full vl/vtype/mask semantics).
			return RV32I_BC_FUNCTION;
#endif
#ifdef RISCV_EXT_ATOMICS
		case RV32A_ATOMIC:
			return RV32I_BC_FUNCTION;
#endif
		case Dyncall::opcode:
			if (Dyncall::valid(instr.whole))
				return RV32I_BC_DYNCALL;
			return RV32I_BC_FUNCTION;
	}
	// Unknown instructions can be custom-handled
	return RV32I_BC_FUNCTION;
} // computed_index_for()

	INSTANTIATE_32_IF_ENABLED(CPU);
	INSTANTIATE_64_IF_ENABLED(CPU);
	INSTANTIATE_128_IF_ENABLED(CPU);
} // riscv
