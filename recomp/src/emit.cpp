#include <algorithm>
#include <tuple>
#include <cstring>
#include "emit.h"

#include <cxxabi.h>

#include <cctype>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <map>

#include "macho.h"

namespace recomp {

namespace {

// Flag bits tracked for liveness. AF is not modelled.
enum : uint8_t { CF = 1, PF = 2, ZF = 4, SF = 8, OF = 16, ALL = 31 };

[[noreturn]] void die(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    throw EmitError(buf);
}

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

// ---- conditions ----

struct Cond {
    const char* expr;
    uint8_t use;
};

bool condition(ZydisMnemonic m, Cond* out) {
    switch (m) {
#define C(J, S, E, U) \
    case ZYDIS_MNEMONIC_##J: \
    case ZYDIS_MNEMONIC_##S: *out = {E, U}; return true;
        C(JO, SETO, "of", OF)
        C(JNO, SETNO, "!of", OF)
        C(JB, SETB, "cf", CF)
        C(JNB, SETNB, "!cf", CF)
        C(JZ, SETZ, "zf", ZF)
        C(JNZ, SETNZ, "!zf", ZF)
        C(JBE, SETBE, "(cf || zf)", CF | ZF)
        C(JNBE, SETNBE, "(!cf && !zf)", CF | ZF)
        C(JS, SETS, "sf", SF)
        C(JNS, SETNS, "!sf", SF)
        C(JP, SETP, "pf", PF)
        C(JNP, SETNP, "!pf", PF)
        C(JL, SETL, "(sf != of)", SF | OF)
        C(JNL, SETNL, "(sf == of)", SF | OF)
        C(JLE, SETLE, "(zf || sf != of)", ZF | SF | OF)
        C(JNLE, SETNLE, "(!zf && sf == of)", ZF | SF | OF)
#undef C
#define CM(CMOV, J) \
    case ZYDIS_MNEMONIC_##CMOV: return condition(ZYDIS_MNEMONIC_##J, out);
        CM(CMOVO, JO) CM(CMOVNO, JNO) CM(CMOVB, JB) CM(CMOVNB, JNB)
        CM(CMOVZ, JZ) CM(CMOVNZ, JNZ) CM(CMOVBE, JBE) CM(CMOVNBE, JNBE)
        CM(CMOVS, JS) CM(CMOVNS, JNS) CM(CMOVP, JP) CM(CMOVNP, JNP)
        CM(CMOVL, JL) CM(CMOVNL, JNL) CM(CMOVLE, JLE) CM(CMOVNLE, JNLE)
#undef CM
    default:
        return false;
    }
}

bool is_cmov(ZydisMnemonic m) { return m >= ZYDIS_MNEMONIC_CMOVB && m <= ZYDIS_MNEMONIC_CMOVZ; }

// ---- operands ----

const char* reg_field(ZydisRegister r) {
    switch (ZydisRegisterGetLargestEnclosing(kMode, r)) {
    case ZYDIS_REGISTER_EAX: return "c.eax";
    case ZYDIS_REGISTER_ECX: return "c.ecx";
    case ZYDIS_REGISTER_EDX: return "c.edx";
    case ZYDIS_REGISTER_EBX: return "c.ebx";
    case ZYDIS_REGISTER_ESP: return "c.esp";
    case ZYDIS_REGISTER_EBP: return "c.ebp";
    case ZYDIS_REGISTER_ESI: return "c.esi";
    case ZYDIS_REGISTER_EDI: return "c.edi";
    default: die("unsupported register %s", ZydisRegisterGetString(r));
    }
}

bool is_high8(ZydisRegister r) {
    return r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH || r == ZYDIS_REGISTER_DH ||
           r == ZYDIS_REGISTER_BH;
}

const char* ctype(unsigned bits) {
    switch (bits) {
    case 8: return "uint8_t";
    case 16: return "uint16_t";
    case 32: return "uint32_t";
    default: die("unsupported operand width %u", bits);
    }
}

std::string ea(const ZydisDecodedOperand& op) {
    const auto& m = op.mem;
    if (m.segment != ZYDIS_REGISTER_DS && m.segment != ZYDIS_REGISTER_SS &&
        m.segment != ZYDIS_REGISTER_ES && m.segment != ZYDIS_REGISTER_NONE &&
        m.segment != ZYDIS_REGISTER_FS)
        die("unsupported segment %s", ZydisRegisterGetString(m.segment));
    std::string e;
    if (m.segment == ZYDIS_REGISTER_FS) e = "c.fs_base";  // Windows: the thread's TEB
    if (m.base != ZYDIS_REGISTER_NONE) e += (e.empty() ? "" : " + ") + std::string(reg_field(m.base));
    if (m.index != ZYDIS_REGISTER_NONE) {
        if (!e.empty()) e += " + ";
        e += reg_field(m.index);
        if (m.scale > 1) e += fmt(" * %u", m.scale);
    }
    const uint32_t disp = static_cast<uint32_t>(m.disp.value);
    if (disp || e.empty()) {
        if (!e.empty()) e += " + ";
        e += fmt("0x%" PRIx32 "u", disp);
    }
    return "(uint32_t)(" + e + ")";
}

// `as_width` sizes immediates by the instruction's operand width: an encoded
// imm8 is sign-extended (Zydis already did so in value.u) and must not be cut
// back to 8 bits.
// Segment selectors as 32-bit Windows sets them (flat code and data, fs the TEB).
uint32_t segment_selector(ZydisRegister r) {
    switch (r) {
    case ZYDIS_REGISTER_CS: return 0x1b;
    case ZYDIS_REGISTER_FS: return 0x3b;
    case ZYDIS_REGISTER_GS: return 0;
    default: return 0x23;
    }
}

std::string read(const ZydisDecodedOperand& op, unsigned as_width = 0) {
    const unsigned w =
        op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && as_width ? as_width : op.size;
    switch (op.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER:
        if (ZydisRegisterGetClass(op.reg.value) == ZYDIS_REGCLASS_SEGMENT)
            return fmt("(%s)0x%xu", ctype(w ? w : 16), segment_selector(op.reg.value));
        if (is_high8(op.reg.value)) return fmt("(uint8_t)(%s >> 8)", reg_field(op.reg.value));
        if (w == 32) return reg_field(op.reg.value);
        return fmt("(%s)%s", ctype(w), reg_field(op.reg.value));
    case ZYDIS_OPERAND_TYPE_MEMORY:
        return fmt("rd%u(M, %s)", w, ea(op).c_str());
    case ZYDIS_OPERAND_TYPE_IMMEDIATE: {
        const uint64_t mask = w == 32 ? 0xffffffffull : (1ull << w) - 1;
        return fmt("(%s)0x%" PRIx64 "u", ctype(w), op.imm.value.u & mask);
    }
    default:
        die("unsupported operand type %d", op.type);
    }
}

std::string write(const ZydisDecodedOperand& op, const std::string& v) {
    const unsigned w = op.size;
    switch (op.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: {
        const char* r = reg_field(op.reg.value);
        if (is_high8(op.reg.value))
            return fmt("%s = (%s & ~0xff00u) | ((uint32_t)(uint8_t)(%s) << 8);", r, r,
                       v.c_str());
        if (w == 8) return fmt("%s = (%s & ~0xffu) | (uint8_t)(%s);", r, r, v.c_str());
        if (w == 16) return fmt("%s = (%s & ~0xffffu) | (uint16_t)(%s);", r, r, v.c_str());
        return fmt("%s = %s;", r, v.c_str());
    }
    case ZYDIS_OPERAND_TYPE_MEMORY:
        return fmt("wr%u(M, %s, %s);", w, ea(op).c_str(), v.c_str());
    default:
        die("cannot write to operand type %d", op.type);
    }
}

// ---- flag effects ----

// fcmovcc conditions, in terms of the integer flags.
const char* fcmov_condition(ZydisMnemonic m, uint8_t* use) {
    switch (m) {
    case ZYDIS_MNEMONIC_FCMOVB: *use = CF; return "cf";
    case ZYDIS_MNEMONIC_FCMOVNB: *use = CF; return "!cf";
    case ZYDIS_MNEMONIC_FCMOVE: *use = ZF; return "zf";
    case ZYDIS_MNEMONIC_FCMOVNE: *use = ZF; return "!zf";
    case ZYDIS_MNEMONIC_FCMOVBE: *use = CF | ZF; return "(cf || zf)";
    case ZYDIS_MNEMONIC_FCMOVNBE: *use = CF | ZF; return "(!cf && !zf)";
    case ZYDIS_MNEMONIC_FCMOVU: *use = PF; return "pf";
    case ZYDIS_MNEMONIC_FCMOVNU: *use = PF; return "!pf";
    default: return nullptr;
    }
}

void flag_effects(Insn& i) {
    const auto m = i.in.mnemonic;
    Cond c;
    if (condition(m, &c)) {
        i.use = c.use;
        return;
    }
    if (fcmov_condition(m, &i.use)) return;
    switch (i.xfer) {
    case Xfer::Call:
    case Xfer::CallImport:
    case Xfer::CallIndirect:
        // Flags are not preserved across calls, except those a FlagAbi names.
        i.def = ALL;
        return;
    default:
        break;
    }
    switch (m) {
    case ZYDIS_MNEMONIC_ADC:
    case ZYDIS_MNEMONIC_SBB:
        i.use = CF;
        i.def = ALL;
        return;
    case ZYDIS_MNEMONIC_ADD:
    case ZYDIS_MNEMONIC_SUB:
    case ZYDIS_MNEMONIC_CMP:
    case ZYDIS_MNEMONIC_AND:
    case ZYDIS_MNEMONIC_OR:
    case ZYDIS_MNEMONIC_XOR:
    case ZYDIS_MNEMONIC_TEST:
    case ZYDIS_MNEMONIC_NEG:
    case ZYDIS_MNEMONIC_UCOMISS:  // set ZF/PF/CF, clear OF/SF
    case ZYDIS_MNEMONIC_COMISS:
    case ZYDIS_MNEMONIC_UCOMISD:
    case ZYDIS_MNEMONIC_COMISD:
    case ZYDIS_MNEMONIC_DIV:   // all flags undefined after division
    case ZYDIS_MNEMONIC_IDIV:
    case ZYDIS_MNEMONIC_MUL:   // SF/ZF/PF are architecturally undefined after
    case ZYDIS_MNEMONIC_IMUL:  // multiplies; compilers never read them
        i.def = ALL;
        return;
    case ZYDIS_MNEMONIC_INC:
    case ZYDIS_MNEMONIC_DEC:
        i.def = ALL & ~CF;  // CF is preserved
        return;
    case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMI:
    case ZYDIS_MNEMONIC_FUCOMIP: case ZYDIS_MNEMONIC_CMPXCHG: case ZYDIS_MNEMONIC_POPFD:
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR:
    case ZYDIS_MNEMONIC_BTC:
        i.def = ALL;
        return;
    case ZYDIS_MNEMONIC_SAHF:
        i.def = CF | PF | ZF | SF;
        return;
    case ZYDIS_MNEMONIC_LAHF:
        i.use = CF | PF | ZF | SF;
        return;
    case ZYDIS_MNEMONIC_PUSHFD:
        i.use = ALL;
        return;
    case ZYDIS_MNEMONIC_CLC:
    case ZYDIS_MNEMONIC_STC:
        i.def = CF;
        return;
    case ZYDIS_MNEMONIC_CMC:
        i.use = CF;
        i.def = CF;
        return;
    case ZYDIS_MNEMONIC_RCL:
    case ZYDIS_MNEMONIC_RCR:
        i.use = CF;
        if (i.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && (i.ops[1].imm.value.u & 31)) i.def = CF | OF;
        else i.may_def = CF | OF;
        return;
    case ZYDIS_MNEMONIC_LOOPE:
    case ZYDIS_MNEMONIC_LOOPNE:
        i.use = ZF;
        return;
    case ZYDIS_MNEMONIC_XADD:
    case ZYDIS_MNEMONIC_BSF:  // only ZF is defined; the rest are undefined
    case ZYDIS_MNEMONIC_BSR:
        i.def = ALL;
        return;
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_SCASB:
    case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
        // With a rep prefix and ecx == 0 nothing is compared.
        if (i.in.attributes & (ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) i.may_def = ALL;
        else i.def = ALL;
        return;
    case ZYDIS_MNEMONIC_CMPSD:  // the string form (the SSE form leaves flags alone)
        if (i.in.operand_count_visible == 0 ||
            i.ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            ZydisRegisterGetClass(i.ops[0].reg.value) != ZYDIS_REGCLASS_XMM) {
            if (i.in.attributes & (ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) i.may_def = ALL;
            else i.def = ALL;
        }
        return;
    case ZYDIS_MNEMONIC_ROL:
    case ZYDIS_MNEMONIC_ROR:
        // CF and OF only; a zero count changes nothing.
        if (i.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            if (i.ops[1].imm.value.u & 31) i.def = CF | OF;
        } else {
            i.may_def = CF | OF;
        }
        return;
    case ZYDIS_MNEMONIC_SHLD:
    case ZYDIS_MNEMONIC_SHRD:
        if (i.ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            if (i.ops[2].imm.value.u & 31) i.def = ALL;
        } else {
            i.may_def = ALL;
        }
        return;
    case ZYDIS_MNEMONIC_SHL:
    case ZYDIS_MNEMONIC_SHR:
    case ZYDIS_MNEMONIC_SAR:
        // A zero count leaves every flag unchanged, so only a constant non-zero
        // count kills earlier flag values; a register count only may write them.
        if (i.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            if (i.ops[1].imm.value.u & 31) i.def = ALL;
        } else {
            i.may_def = ALL;
        }
        return;
    default:
        return;
    }
}

// ---- one instruction ----

class Emitter {
public:
    Emitter(std::string* out, const Image* image, EmitResult* res, const DecodedFunction* fn,
            const FlagAbi* abi)
        : out_(out), image_(image), res_(res), fn_(fn), abi_(abi) {}

    // Whether function `t` reads the flags of the code that hands over to it.
    bool reads_flags(uint32_t t) const { return !abi_ || abi_->in.count(t); }

    void line(const std::string& s) { *out_ += "        " + s + "\n"; }

    void szp(unsigned w, uint8_t want, const char* indent = "") {
        if (want & ZF) line(fmt("%szf = r == 0;", indent));
        if (want & SF) line(fmt("%ssf = (r >> %u) & 1;", indent, w - 1));
        if (want & PF) line(fmt("%spf = parity(r);", indent));
    }

    // PE: functions may be entered with live flags (code split at a start
    // discovery found inside it, conditional tail calls), so transfers to
    // other functions other than calls pass them in the Context's eflags.
    bool passes_flags() const { return image_ && image_->is_pe(); }
    void store_flags() {
        if (passes_flags())
            line("c.eflags = (c.eflags & ~0x8d5u) | (uint32_t)cf | (uint32_t)pf << 2 | (uint32_t)zf << 6 | "
                 "(uint32_t)sf << 7 | (uint32_t)of << 11;");
    }

    void load_flags() {
        line("cf = c.eflags & 1; pf = c.eflags >> 2 & 1; zf = c.eflags >> 6 & 1; sf = c.eflags >> 7 & 1; "
             "of = c.eflags >> 11 & 1;");
    }

    void push_return(const Insn& i) {
        line("c.esp -= 4;");
        line(fmt("wr32(M, c.esp, 0x%08xu);", i.addr + i.in.length));
    }

    // C++ call expression for a direct call/jump target (function or stub).
    std::string callee(uint32_t target, bool via_stub) {
        if (via_stub) {
            if (!image_) die("import call without an image");
            const Import& imp = image_->stubs().at(target);
            if (!imp.internal) {
                res_->imports.insert(imp.name);
                return import_symbol(imp.name) + "(c);";
            }
            target = imp.internal;
        }
        res_->callees.insert(target);
        return func_symbol(target) + "(c);";
    }

    // ST(i) index of an x87 register operand.
    static int sti(const ZydisDecodedOperand& op) {
        return op.reg.value - ZYDIS_REGISTER_ST0;
    }

    // Value of an x87 memory source operand as an F80 expression.
    std::string fp_source(const ZydisDecodedOperand& op, bool integer) {
        const std::string a = ea(op);
        if (integer) {
            switch (op.size) {
            case 16: return fmt("x87::from_int((int16_t)rd16(M, %s))", a.c_str());
            case 32: return fmt("x87::from_int((int32_t)rd32(M, %s))", a.c_str());
            case 64: return fmt("x87::from_int((int64_t)rd64(M, %s))", a.c_str());
            default: break;
            }
        } else {
            switch (op.size) {
            case 32: return fmt("x87::from_f32(rd32(M, %s))", a.c_str());
            case 64: return fmt("x87::from_f64(rd64(M, %s))", a.c_str());
            case 80: return fmt("rd80(M, %s)", a.c_str());
            default: break;
            }
        }
        die("unsupported x87 operand size %u", op.size);
    }

    void x87(const Insn& i) {
        const auto m = i.in.mnemonic;
        const auto* o = i.ops;
        const unsigned n = i.in.operand_count_visible;
        const bool mem = n >= 1 && o[0].type == ZYDIS_OPERAND_TYPE_MEMORY;
        const char* F = "c.fpu";
        switch (m) {
        case ZYDIS_MNEMONIC_FWAIT:
        case ZYDIS_MNEMONIC_FNOP:
            return;
        case ZYDIS_MNEMONIC_FLD:
            if (mem) line(fmt("x87::push(%s, %s);", F, fp_source(o[0], false).c_str()));
            else line(fmt("{ F80 v = x87::get(%s, %d); x87::push(%s, v); }", F, sti(o[0]), F));
            return;
        case ZYDIS_MNEMONIC_FILD:
            line(fmt("x87::push(%s, %s);", F, fp_source(o[0], true).c_str()));
            return;
        case ZYDIS_MNEMONIC_FLDZ:
            line(fmt("x87::push(%s, x87::kZero);", F));
            return;
        case ZYDIS_MNEMONIC_FLD1:
            line(fmt("x87::push(%s, x87::kOne);", F));
            return;
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP: {
            if (mem) {
                const std::string a = ea(o[0]);
                const std::string v = fmt("x87::get(%s, 0)", F);
                if (o[0].size == 32) line(fmt("wr32(M, %s, x87::to_f32(%s, %s));", a.c_str(), F, v.c_str()));
                else if (o[0].size == 64) line(fmt("wr64(M, %s, x87::to_f64(%s, %s));", a.c_str(), F, v.c_str()));
                else if (o[0].size == 80) line(fmt("wr80(M, %s, %s);", a.c_str(), v.c_str()));
                else die("unsupported fst size %u at %08x", o[0].size, i.addr);
            } else {
                line(fmt("x87::set(%s, %d, x87::get(%s, 0));", F, sti(o[0]), F));
            }
            if (m == ZYDIS_MNEMONIC_FSTP) line(fmt("x87::pop(%s);", F));
            return;
        }
        case ZYDIS_MNEMONIC_FIST:
        case ZYDIS_MNEMONIC_FISTP:
        case ZYDIS_MNEMONIC_FISTTP: {
            const unsigned w = o[0].size;
            if (w != 16 && w != 32 && w != 64) die("unsupported fist size %u at %08x", w, i.addr);
            line(fmt("int64_t v = x87::to_int(%s, x87::get(%s, 0), %u, %s);", F, F, w,
                     m == ZYDIS_MNEMONIC_FISTTP ? "true" : "false"));
            line(fmt("wr%u(M, %s, (uint%u_t)v);", w, ea(o[0]).c_str(), w));
            if (m != ZYDIS_MNEMONIC_FIST) line(fmt("x87::pop(%s);", F));
            return;
        }
        case ZYDIS_MNEMONIC_FXCH: {
            const int k = n ? sti(o[0]) : 1;
            line(fmt("F80 a = x87::get(%s, 0), b = x87::get(%s, %d);", F, F, k));
            line(fmt("x87::set(%s, 0, b); x87::set(%s, %d, a);", F, F, k));
            return;
        }
        case ZYDIS_MNEMONIC_FCHS:
            line(fmt("x87::set(%s, 0, x87::chs(x87::get(%s, 0)));", F, F));
            return;
        case ZYDIS_MNEMONIC_FABS:
            line(fmt("x87::set(%s, 0, x87::abs(x87::get(%s, 0)));", F, F));
            return;
        case ZYDIS_MNEMONIC_FLDCW:
            line(fmt("%s.cw = rd16(M, %s);", F, ea(o[0]).c_str()));
            return;
        case ZYDIS_MNEMONIC_FNSTCW:
            line(fmt("wr16(M, %s, %s.cw);", ea(o[0]).c_str(), F));
            return;
        case ZYDIS_MNEMONIC_FNSTSW:
            if (mem) line(fmt("wr16(M, %s, x87::status(%s));", ea(o[0]).c_str(), F));
            else line(fmt("c.eax = (c.eax & ~0xffffu) | x87::status(%s);", F));
            return;
        case ZYDIS_MNEMONIC_FCOM: case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FUCOM: case ZYDIS_MNEMONIC_FUCOMP: case ZYDIS_MNEMONIC_FUCOMPP:
        case ZYDIS_MNEMONIC_FICOM: case ZYDIS_MNEMONIC_FICOMP: case ZYDIS_MNEMONIC_FTST: {
            // ST0 against a memory operand, ST(i) (ST1 by default) or zero.
            const bool integer = m == ZYDIS_MNEMONIC_FICOM || m == ZYDIS_MNEMONIC_FICOMP;
            std::string b;
            if (m == ZYDIS_MNEMONIC_FTST) b = "x87::kZero";
            else if (mem) b = fp_source(o[0], integer);
            else {
                // Zydis lists st0 first when it shows both registers.
                int k = 1;
                for (unsigned q = 0; q < n; q++)
                    if (o[q].type == ZYDIS_OPERAND_TYPE_REGISTER && sti(o[q]) != 0) k = sti(o[q]);
                b = fmt("x87::get(%s, %d)", F, k);
            }
            line(fmt("x87::set_compare(%s, x87::compare(x87::get(%s, 0), %s));", F, F, b.c_str()));
            const int pops = (m == ZYDIS_MNEMONIC_FCOMPP || m == ZYDIS_MNEMONIC_FUCOMPP) ? 2
                             : (m == ZYDIS_MNEMONIC_FCOMP || m == ZYDIS_MNEMONIC_FUCOMP ||
                                m == ZYDIS_MNEMONIC_FICOMP) ? 1 : 0;
            for (int k = 0; k < pops; k++) line(fmt("x87::pop(%s);", F));
            return;
        }
        case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FUCOMIP: {
            int k = 1;
            for (unsigned q = 0; q < n; q++)
                if (o[q].type == ZYDIS_OPERAND_TYPE_REGISTER && sti(o[q]) != 0) k = sti(o[q]);
            if (want_ & ALL) {
                line(fmt("const int r = x87::compare(x87::get(%s, 0), x87::get(%s, %d));", F, F, k));
                if (want_ & ZF) line("zf = r == 0 || r == 2;");
                if (want_ & PF) line("pf = r == 2;");
                if (want_ & CF) line("cf = r == -1 || r == 2;");
                if (want_ & OF) line("of = false;");
                if (want_ & SF) line("sf = false;");
            }
            if (m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) line(fmt("x87::pop(%s);", F));
            return;
        }
        case ZYDIS_MNEMONIC_FXAM:
            line(fmt("x87::examine(%s);", F));
            return;
        case ZYDIS_MNEMONIC_FSQRT:
            line(fmt("x87::set(%s, 0, x87::sqrt(%s, x87::get(%s, 0)));", F, F, F));
            return;
        case ZYDIS_MNEMONIC_FRNDINT:
            line(fmt("x87::set(%s, 0, x87::rndint(%s, x87::get(%s, 0)));", F, F, F));
            return;
        case ZYDIS_MNEMONIC_FSCALE:
            line(fmt("x87::set(%s, 0, x87::scale(x87::get(%s, 0), x87::get(%s, 1)));", F, F, F));
            return;
        case ZYDIS_MNEMONIC_FPREM:
        case ZYDIS_MNEMONIC_FPREM1:
            line(fmt("x87::set(%s, 0, x87::prem(%s, x87::get(%s, 0), x87::get(%s, 1), %s));", F, F, F, F,
                     m == ZYDIS_MNEMONIC_FPREM1 ? "true" : "false"));
            return;
        case ZYDIS_MNEMONIC_F2XM1:
            line(fmt("x87::set(%s, 0, x87::f2xm1(x87::get(%s, 0)));", F, F));
            return;
        case ZYDIS_MNEMONIC_FSIN:
        case ZYDIS_MNEMONIC_FCOS:
            line(fmt("x87::set(%s, 0, x87::%s(x87::get(%s, 0)));", F,
                     m == ZYDIS_MNEMONIC_FSIN ? "sin" : "cos", F));
            line(fmt("%s.sw &= ~0x400u;", F));  // C2 = 0: the operand was in range
            return;
        case ZYDIS_MNEMONIC_FSINCOS:
            line(fmt("{ F80 v = x87::get(%s, 0); x87::set(%s, 0, x87::sin(v)); x87::push(%s, x87::cos(v)); }",
                     F, F, F));
            line(fmt("%s.sw &= ~0x400u;", F));
            return;
        case ZYDIS_MNEMONIC_FPTAN:
            line(fmt("x87::set(%s, 0, x87::tan(x87::get(%s, 0)));", F, F));
            line(fmt("x87::push(%s, x87::kOne);", F));
            line(fmt("%s.sw &= ~0x400u;", F));
            return;
        case ZYDIS_MNEMONIC_FYL2X:
        case ZYDIS_MNEMONIC_FPATAN:
            // ST1 = f(ST1, ST0), then pop.
            line(fmt("x87::set(%s, 1, x87::%s(x87::get(%s, 1), x87::get(%s, 0)));", F,
                     m == ZYDIS_MNEMONIC_FYL2X ? "yl2x" : "patan", F, F));
            line(fmt("x87::pop(%s);", F));
            return;
        case ZYDIS_MNEMONIC_FLDPI: line(fmt("x87::push(%s, x87::kPi);", F)); return;
        case ZYDIS_MNEMONIC_FLDL2E: line(fmt("x87::push(%s, x87::kL2e);", F)); return;
        case ZYDIS_MNEMONIC_FLDL2T: line(fmt("x87::push(%s, x87::kL2t);", F)); return;
        case ZYDIS_MNEMONIC_FLDLG2: line(fmt("x87::push(%s, x87::kLg2);", F)); return;
        case ZYDIS_MNEMONIC_FLDLN2: line(fmt("x87::push(%s, x87::kLn2);", F)); return;
        case ZYDIS_MNEMONIC_FNCLEX:
            return;  // exceptions are masked and never recorded
        case ZYDIS_MNEMONIC_FNINIT:
            line(fmt("x87::init(%s);", F));
            return;
        case ZYDIS_MNEMONIC_FFREE:
        case ZYDIS_MNEMONIC_FFREEP:
            line(fmt("%s.valid &= ~(1u << ((%s.top + %d) & 7));", F, F, sti(o[0])));
            if (m == ZYDIS_MNEMONIC_FFREEP) line(fmt("%s.top = (%s.top + 1) & 7;", F, F));
            return;
        case ZYDIS_MNEMONIC_FDECSTP: line(fmt("%s.top = (%s.top - 1) & 7;", F, F)); return;
        case ZYDIS_MNEMONIC_FINCSTP: line(fmt("%s.top = (%s.top + 1) & 7;", F, F)); return;
        case ZYDIS_MNEMONIC_FNSTENV: line(fmt("x87::store_env(%s, M + %s);", F, ea(o[0]).c_str())); return;
        case ZYDIS_MNEMONIC_FLDENV: line(fmt("x87::load_env(%s, M + %s);", F, ea(o[0]).c_str())); return;
        case ZYDIS_MNEMONIC_FNSAVE: line(fmt("x87::save(%s, M + %s);", F, ea(o[0]).c_str())); return;
        case ZYDIS_MNEMONIC_FRSTOR: line(fmt("x87::restore(%s, M + %s);", F, ea(o[0]).c_str())); return;
        default:
            break;
        }
        uint8_t use;
        if (const char* cond = fcmov_condition(m, &use)) {
            const std::string e = cond[0] == '(' ? cond : fmt("(%s)", cond);
            line(fmt("if %s x87::set(%s, 0, x87::get(%s, %d));", e.c_str(), F, F, sti(o[1])));
            return;
        }
        // Arithmetic: fop mem (ST0 op= mem), fop st(d), st(s), and the popping forms.
        const char* op = nullptr;
        bool reverse = false, popping = false, integer = false;
        switch (m) {
        case ZYDIS_MNEMONIC_FADDP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FADD: op = "add"; break;
        case ZYDIS_MNEMONIC_FIADD: op = "add"; integer = true; break;
        case ZYDIS_MNEMONIC_FSUBP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FSUB: op = "sub"; break;
        case ZYDIS_MNEMONIC_FISUB: op = "sub"; integer = true; break;
        case ZYDIS_MNEMONIC_FSUBRP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FSUBR: op = "sub"; reverse = true; break;
        case ZYDIS_MNEMONIC_FISUBR: op = "sub"; reverse = true; integer = true; break;
        case ZYDIS_MNEMONIC_FMULP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FMUL: op = "mul"; break;
        case ZYDIS_MNEMONIC_FIMUL: op = "mul"; integer = true; break;
        case ZYDIS_MNEMONIC_FDIVP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FDIV: op = "div"; break;
        case ZYDIS_MNEMONIC_FIDIV: op = "div"; integer = true; break;
        case ZYDIS_MNEMONIC_FDIVRP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FDIVR: op = "div"; reverse = true; break;
        case ZYDIS_MNEMONIC_FIDIVR: op = "div"; reverse = true; integer = true; break;
        default: die("unsupported x87 instruction at %08x: %s", i.addr, i.text.c_str());
        }
        int dst = 0;
        std::string a, b;
        if (mem) {
            a = fmt("x87::get(%s, 0)", F);
            b = fp_source(o[0], integer);
        } else {
            int s = 0;
            if (n >= 2) dst = sti(o[0]), s = sti(o[1]);
            else if (popping) dst = 1, s = 0;  // faddp etc. without operands: st(1), st
            else die("unsupported x87 form at %08x: %s", i.addr, i.text.c_str());
            a = fmt("x87::get(%s, %d)", F, dst);
            b = fmt("x87::get(%s, %d)", F, s);
        }
        if (reverse) std::swap(a, b);
        line(fmt("x87::set(%s, %d, x87::%s(%s, %s, %s));", F, dst, op, F, a.c_str(), b.c_str()));
        if (popping) line(fmt("x87::pop(%s);", F));
    }



    // ---- string instructions ----
    // Element size from the mnemonic's last letter (b, w, d).
    static unsigned string_size(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_LODSB:
        case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_SCASB:
            return 8;
        case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_LODSW:
        case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_SCASW:
            return 16;
        default:
            return 32;
        }
    }

    void string_op(const Insn& i, uint8_t want) {
        const auto m = i.in.mnemonic;
        const unsigned w = string_size(m);
        const char* T = ctype(w);
        const bool rep = i.in.attributes &
                         (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE);
        const bool repe = i.in.attributes & ZYDIS_ATTRIB_HAS_REPE;
        const bool repne = i.in.attributes & ZYDIS_ATTRIB_HAS_REPNE;
        const unsigned bytes = w / 8;
        line(fmt("const uint32_t step = c.df ? 0u - %uu : %uu;", bytes, bytes));
        std::string body;
        bool compares = false;
        switch (m) {
        case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
            body = fmt("wr%u(M, c.edi, rd%u(M, c.esi)); c.esi += step; c.edi += step;", w, w);
            break;
        case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
            body = fmt("wr%u(M, c.edi, (%s)c.eax); c.edi += step;", w, T);
            break;
        case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
            body = w == 32 ? "c.eax = rd32(M, c.esi); c.esi += step;"
                 : fmt("c.eax = (c.eax & ~0x%xu) | rd%u(M, c.esi); c.esi += step;",
                       w == 8 ? 0xff : 0xffff, w);
            break;
        case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
            body = fmt("a = rd%u(M, c.esi); b = rd%u(M, c.edi); c.esi += step; c.edi += step;", w, w);
            compares = true;
            break;
        default:  // scas
            body = fmt("a = (%s)c.eax; b = rd%u(M, c.edi); c.edi += step;", T, w);
            compares = true;
            break;
        }
        if (compares) {
            line(fmt("%s a = 0, b = 0, r = 0;", T));
            body += fmt(" r = (%s)(a - b);", T);
        }
        if (!rep) {
            line(body);
        } else {
            // With ecx == 0 nothing runs and the flags keep their values.
            if (compares) line("bool ran = false;");
            line("while (c.ecx) {");
            line("    " + body);
            line("    c.ecx--;");
            if (compares) line("    ran = true;");
            if (repe && compares) line("    if (r != 0) break;");
            if (repne && compares) line("    if (r == 0) break;");
            line("}");
        }
        if (compares && (want & ALL)) {
            const char* in = rep ? "    " : "";
            if (rep) line("if (ran) {");
            if (want & CF) line(fmt("%scf = a < b;", in));
            if (want & OF) line(fmt("%sof = (((a ^ b) & (a ^ r)) >> %u) & 1;", in, w - 1));
            szp(w, want, in);
            if (rep) line("}");
        }
    }

    // ---- SSE ----

    static bool is_xmm(const ZydisDecodedOperand& op) {
        return op.type == ZYDIS_OPERAND_TYPE_REGISTER &&
               ZydisRegisterGetClass(op.reg.value) == ZYDIS_REGCLASS_XMM;
    }
    static std::string xmm(const ZydisDecodedOperand& op) {
        return fmt("c.xmm[%d]", op.reg.value - ZYDIS_REGISTER_XMM0);
    }

    // An xmm or memory source as an Xmm value; memory reads `bits` bits into
    // the low lane(s) (the rest zero; helpers only use the lanes they need).
    std::string xsrc(const ZydisDecodedOperand& op, unsigned bits) {
        if (is_xmm(op)) return xmm(op);
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY) die("unexpected SSE source operand");
        const std::string a = ea(op);
        switch (bits) {
        case 32: return fmt("sse::from32(rd32(M, %s))", a.c_str());
        case 64: return fmt("sse::from64(rd64(M, %s))", a.c_str());
        case 128: return fmt("sse::ld128(M, %s)", a.c_str());
        default: die("unsupported SSE source width %u", bits);
        }
    }


    static bool is_mmx(const ZydisDecodedOperand& op) {
        return op.type == ZYDIS_OPERAND_TYPE_REGISTER &&
               ZydisRegisterGetClass(op.reg.value) == ZYDIS_REGCLASS_MMX;
    }
    static int mmn(const ZydisDecodedOperand& op) { return op.reg.value - ZYDIS_REGISTER_MM0; }

    // A 64-bit MMX source: register or m64.
    std::string msrc(const ZydisDecodedOperand& op) {
        if (is_mmx(op)) return fmt("x87::mm(c.fpu, %d)", mmn(op));
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) return fmt("rd64(M, %s)", ea(op).c_str());
        die("unexpected MMX source operand");
    }

    // MMX instructions (the game has a few, in Wwise's sample converters).
    void mmx(const Insn& i) {
        const auto m = i.in.mnemonic;
        const auto* o = i.ops;
        auto set = [&](const std::string& v) {
            line(fmt("x87::set_mm(c.fpu, %d, %s);", mmn(o[0]), v.c_str()));
        };
        auto bin = [&](const char* fn) {
            set(fmt("sse::mmx(sse::%s, x87::mm(c.fpu, %d), %s)", fn, mmn(o[0]), msrc(o[1]).c_str()));
        };
        auto shift = [&](const char* fn) {
            const std::string n = o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE
                                      ? fmt("%uu", (unsigned)(o[1].imm.value.u & 0xff))
                                      : msrc(o[1]);
            set(fmt("sse::mmx_shift(sse::%s, x87::mm(c.fpu, %d), %s)", fn, mmn(o[0]), n.c_str()));
        };
        auto unpack = [&](const char* kind, const char* low) {
            set(fmt("sse::mmx_%s(sse::%s, x87::mm(c.fpu, %d), %s)", kind, low, mmn(o[0]),
                    msrc(o[1]).c_str()));
        };
        switch (m) {
        case ZYDIS_MNEMONIC_MOVQ:
            if (is_mmx(o[0])) set(msrc(o[1]));
            else line(fmt("wr64(M, %s, x87::mm(c.fpu, %d));", ea(o[0]).c_str(), mmn(o[1])));
            return;
        case ZYDIS_MNEMONIC_MOVD:
            if (is_mmx(o[0])) set(fmt("(uint64_t)%s", read(o[1], 32).c_str()));
            else line(write(o[0], fmt("(uint32_t)x87::mm(c.fpu, %d)", mmn(o[1]))));
            return;
        case ZYDIS_MNEMONIC_CVTPI2PS:
            line(fmt("%s = sse::cvtpi2ps(%s, %s);", xmm(o[0]).c_str(), xmm(o[0]).c_str(),
                     msrc(o[1]).c_str()));
            return;
        case ZYDIS_MNEMONIC_PADDSW: bin("paddsw"); return;
        case ZYDIS_MNEMONIC_PSUBSW: bin("psubsw"); return;
        case ZYDIS_MNEMONIC_PADDUSW: bin("paddusw"); return;
        case ZYDIS_MNEMONIC_PSUBUSW: bin("psubusw"); return;
        case ZYDIS_MNEMONIC_PSUBW: bin("psubw"); return;
        case ZYDIS_MNEMONIC_PSUBD: bin("psubd"); return;
        case ZYDIS_MNEMONIC_PADDB: bin("paddb"); return;
        case ZYDIS_MNEMONIC_PSUBB: bin("psubb"); return;
        case ZYDIS_MNEMONIC_PMULLW: bin("pmullw"); return;
        case ZYDIS_MNEMONIC_PMULHW: bin("pmulhw"); return;
        case ZYDIS_MNEMONIC_PMADDWD: bin("pmaddwd"); return;
        case ZYDIS_MNEMONIC_PMULUDQ: bin("pmuludq"); return;
        case ZYDIS_MNEMONIC_PCMPEQW: bin("pcmpeqw"); return;
        case ZYDIS_MNEMONIC_PCMPEQB: bin("pcmpeqb"); return;
        case ZYDIS_MNEMONIC_PCMPEQD: bin("pcmpeqd"); return;
        case ZYDIS_MNEMONIC_PMINSW: bin("pminsw"); return;
        case ZYDIS_MNEMONIC_PMAXSW: bin("pmaxsw"); return;
        case ZYDIS_MNEMONIC_PACKSSDW:
        case ZYDIS_MNEMONIC_PACKSSWB:
        case ZYDIS_MNEMONIC_PACKUSWB:
            set(fmt("sse::mmx_pack(sse::%s, x87::mm(c.fpu, %d), %s)",
                    m == ZYDIS_MNEMONIC_PACKSSDW ? "packssdw" : m == ZYDIS_MNEMONIC_PACKSSWB ? "packsswb" : "packuswb",
                    mmn(o[0]), msrc(o[1]).c_str()));
            return;
        case ZYDIS_MNEMONIC_PSHUFW:
            set(fmt("sse::pshufw(%s, %d)", msrc(o[1]).c_str(), (int)(o[2].imm.value.u & 0xff)));
            return;
        case ZYDIS_MNEMONIC_PEXTRW:
            line(write(o[0], fmt("(uint32_t)(x87::mm(c.fpu, %d) >> %d & 0xffff)", mmn(o[1]),
                                 16 * (int)(o[2].imm.value.u & 3))));
            return;
        case ZYDIS_MNEMONIC_PINSRW: {
            const int sh = 16 * (int)(o[2].imm.value.u & 3);
            set(fmt("(x87::mm(c.fpu, %d) & ~(0xffffull << %d)) | (uint64_t)(uint16_t)%s << %d", mmn(o[0]), sh,
                    read(o[1], 16).c_str(), sh));
            return;
        }
        case ZYDIS_MNEMONIC_PMOVMSKB:
            line(write(o[0], fmt("sse::pmovmskb(sse::from64(x87::mm(c.fpu, %d)), 8)", mmn(o[1]))));
            return;
        case ZYDIS_MNEMONIC_CVTTPS2PI:
        case ZYDIS_MNEMONIC_CVTPS2PI:
            set(fmt("sse::%s(%s)", m == ZYDIS_MNEMONIC_CVTTPS2PI ? "cvttps2pi" : "cvtps2pi",
                    xsrc(o[1], 64).c_str()));
            return;
        case ZYDIS_MNEMONIC_PAND: bin("pand"); return;
        case ZYDIS_MNEMONIC_PANDN: bin("pandn"); return;
        case ZYDIS_MNEMONIC_POR: bin("por"); return;
        case ZYDIS_MNEMONIC_PXOR: bin("pxor"); return;
        case ZYDIS_MNEMONIC_PADDD: bin("paddd"); return;
        case ZYDIS_MNEMONIC_PADDW: bin("paddw"); return;
        case ZYDIS_MNEMONIC_PCMPGTW: bin("pcmpgtw"); return;
        case ZYDIS_MNEMONIC_PCMPGTD: bin("pcmpgtd"); return;
        case ZYDIS_MNEMONIC_PSLLD: shift("pslld"); return;
        case ZYDIS_MNEMONIC_PSRLD: shift("psrld"); return;
        case ZYDIS_MNEMONIC_PSRAD: shift("psrad"); return;
        case ZYDIS_MNEMONIC_PSLLW: shift("psllw"); return;
        case ZYDIS_MNEMONIC_PSRLW: shift("psrlw"); return;
        case ZYDIS_MNEMONIC_PSRAW: shift("psraw"); return;
        case ZYDIS_MNEMONIC_PSLLQ: shift("psllq"); return;
        case ZYDIS_MNEMONIC_PSRLQ: shift("psrlq"); return;
        case ZYDIS_MNEMONIC_PUNPCKLBW: unpack("punpckl", "punpcklbw"); return;
        case ZYDIS_MNEMONIC_PUNPCKLWD: unpack("punpckl", "punpcklwd"); return;
        case ZYDIS_MNEMONIC_PUNPCKLDQ: unpack("punpckl", "punpckldq"); return;
        case ZYDIS_MNEMONIC_PUNPCKHBW: unpack("punpckh", "punpcklbw"); return;
        case ZYDIS_MNEMONIC_PUNPCKHWD: unpack("punpckh", "punpcklwd"); return;
        case ZYDIS_MNEMONIC_PUNPCKHDQ: unpack("punpckh", "punpckldq"); return;
        default:
            die("unsupported MMX instruction at %08x: %s", i.addr, i.text.c_str());
        }
    }

    // Returns false if this is not an SSE form (string movsd/cmpsd).
    bool sse(const Insn& i, uint8_t want) {
        const auto m = i.in.mnemonic;
        const auto* o = i.ops;
        const unsigned n = i.in.operand_count_visible;
        if (m == ZYDIS_MNEMONIC_LDMXCSR) {
            line(fmt("sse::ldmxcsr(c, rd32(M, %s));", ea(o[0]).c_str()));
            return true;
        }
        if (m == ZYDIS_MNEMONIC_STMXCSR) {
            line(fmt("wr32(M, %s, c.mxcsr);", ea(o[0]).c_str()));
            return true;
        }
        bool any_xmm = false;
        for (unsigned k = 0; k < n; k++) any_xmm |= is_xmm(o[k]) || is_mmx(o[k]);
        if (!any_xmm && (m == ZYDIS_MNEMONIC_MOVSD || m == ZYDIS_MNEMONIC_CMPSD))
            return false;  // the string instructions of the same name
        for (unsigned k = 0; k < n; k++)
            if (is_mmx(o[k])) return mmx(i), true;
        auto binary = [&](const char* fn, unsigned bits) {
            line(fmt("%s = sse::%s(%s, %s);", xmm(o[0]).c_str(), fn, xmm(o[0]).c_str(),
                     xsrc(o[1], bits).c_str()));
        };
        auto with_imm = [&](const char* fn, unsigned bits) {
            line(fmt("%s = sse::%s(%s, %s, %d);", xmm(o[0]).c_str(), fn, xmm(o[0]).c_str(),
                     xsrc(o[1], bits).c_str(), (int)(o[2].imm.value.u & 0xff)));
        };
        auto shift = [&](const char* fn) {
            if (o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                line(fmt("%s = sse::%s(%s, %u);", xmm(o[0]).c_str(), fn, xmm(o[0]).c_str(),
                         (unsigned)(o[1].imm.value.u & 0xff)));
            else
                line(fmt("%s = sse::%s(%s, sse::u64(%s, 0));", xmm(o[0]).c_str(), fn,
                         xmm(o[0]).c_str(), xsrc(o[1], 128).c_str()));
        };
        switch (m) {
#define B(MN, FN, BITS) case ZYDIS_MNEMONIC_##MN: binary(FN, BITS); return true;
        B(ADDSS, "addss", 32) B(SUBSS, "subss", 32) B(MULSS, "mulss", 32) B(DIVSS, "divss", 32)
        B(MINSS, "minss", 32) B(MAXSS, "maxss", 32) B(SQRTSS, "sqrtss", 32)
        B(RCPSS, "rcpss", 32) B(RSQRTSS, "rsqrtss", 32) B(CVTSS2SD, "cvtss2sd", 32)
        B(ADDSD, "addsd", 64) B(SUBSD, "subsd", 64) B(MULSD, "mulsd", 64) B(DIVSD, "divsd", 64)
        B(MINSD, "minsd", 64) B(MAXSD, "maxsd", 64) B(SQRTSD, "sqrtsd", 64)
        B(CVTSD2SS, "cvtsd2ss", 64)
        B(ADDPS, "addps", 128) B(SUBPS, "subps", 128) B(MULPS, "mulps", 128)
        B(DIVPS, "divps", 128) B(MINPS, "minps", 128) B(MAXPS, "maxps", 128)
        B(SQRTPS, "sqrtps", 128) B(RCPPS, "rcpps", 128) B(RSQRTPS, "rsqrtps", 128)
        B(ADDPD, "addpd", 128) B(SUBPD, "subpd", 128) B(MULPD, "mulpd", 128)
        B(DIVPD, "divpd", 128) B(MINPD, "minpd", 128) B(MAXPD, "maxpd", 128)
        B(SQRTPD, "sqrtpd", 128) B(HADDPS, "haddps", 128) B(HADDPD, "haddpd", 128)
        B(ANDPS, "andps", 128) B(ANDNPS, "andnps", 128) B(ORPS, "orps", 128)
        B(XORPS, "xorps", 128) B(ANDPD, "andps", 128) B(ANDNPD, "andnps", 128)
        B(ORPD, "orps", 128) B(XORPD, "xorps", 128)
        B(UNPCKLPS, "unpcklps", 128) B(UNPCKHPS, "unpckhps", 128)
        B(UNPCKLPD, "unpcklpd", 128) B(UNPCKHPD, "unpckhpd", 128)
        B(MOVHLPS, "movhlps", 128) B(MOVLHPS, "movlhps", 128)
        B(CVTDQ2PS, "cvtdq2ps", 128) B(CVTDQ2PD, "cvtdq2pd", 64)
        B(CVTTPS2DQ, "cvttps2dq", 128) B(CVTPS2DQ, "cvtps2dq", 128)
        B(CVTTPD2DQ, "cvttpd2dq", 128) B(CVTPS2PD, "cvtps2pd", 64) B(CVTPD2PS, "cvtpd2ps", 128)
        B(PADDD, "paddd", 128) B(PSUBD, "psubd", 128) B(PADDQ, "paddq", 128)
        B(PSUBQ, "psubq", 128) B(PADDW, "paddw", 128) B(PSUBW, "psubw", 128)
        B(PAND, "pand", 128) B(PANDN, "pandn", 128) B(POR, "por", 128) B(PXOR, "pxor", 128)
        B(PCMPEQD, "pcmpeqd", 128) B(PCMPGTD, "pcmpgtd", 128) B(PCMPGTW, "pcmpgtw", 128)
        B(PUNPCKLBW, "punpcklbw", 128) B(PUNPCKHBW, "punpckhbw", 128)
        B(PUNPCKLWD, "punpcklwd", 128) B(PUNPCKHWD, "punpckhwd", 128)
        B(PUNPCKLDQ, "punpckldq", 128) B(PUNPCKHDQ, "punpckhdq", 128)
        B(PUNPCKLQDQ, "punpcklqdq", 128) B(PUNPCKHQDQ, "punpckhqdq", 128)
        B(PACKSSDW, "packssdw", 128) B(PACKSSWB, "packsswb", 128) B(PACKUSWB, "packuswb", 128)
        B(PADDSW, "paddsw", 128) B(PSUBSW, "psubsw", 128) B(PADDUSW, "paddusw", 128)
        B(PSUBUSW, "psubusw", 128) B(PADDB, "paddb", 128) B(PSUBB, "psubb", 128)
        B(PMULLW, "pmullw", 128) B(PMULHW, "pmulhw", 128) B(PMULHUW, "pmulhuw", 128)
        B(PMADDWD, "pmaddwd", 128) B(PMULUDQ, "pmuludq", 128) B(PCMPEQW, "pcmpeqw", 128)
        B(PCMPEQB, "pcmpeqb", 128) B(PMINSW, "pminsw", 128) B(PMAXSW, "pmaxsw", 128)
#undef B
        case ZYDIS_MNEMONIC_PSHUFLW: with_imm("pshuflw", 128); return true;
        case ZYDIS_MNEMONIC_PSHUFHW: with_imm("pshufhw", 128); return true;
        case ZYDIS_MNEMONIC_PMOVMSKB:
            line(write(o[0], fmt("sse::pmovmskb(%s, 16)", xmm(o[1]).c_str())));
            return true;
        case ZYDIS_MNEMONIC_PEXTRW:
            line(write(o[0], fmt("(uint32_t)sse::u16(%s, %d)", xmm(o[1]).c_str(), (int)(o[2].imm.value.u & 7))));
            return true;
        case ZYDIS_MNEMONIC_PINSRW:
            line(fmt("sse::set16(%s, %d, (uint16_t)%s);", xmm(o[0]).c_str(), (int)(o[2].imm.value.u & 7),
                     read(o[1], 16).c_str()));
            return true;
        case ZYDIS_MNEMONIC_SHUFPS: with_imm("shufps", 128); return true;
        case ZYDIS_MNEMONIC_SHUFPD: with_imm("shufpd", 128); return true;
        case ZYDIS_MNEMONIC_PSHUFD: with_imm("pshufd", 128); return true;
        case ZYDIS_MNEMONIC_CMPPS: with_imm("cmpps", 128); return true;
        case ZYDIS_MNEMONIC_CMPPD: with_imm("cmppd", 128); return true;
        case ZYDIS_MNEMONIC_CMPSS: with_imm("cmpss", 32); return true;
        case ZYDIS_MNEMONIC_CMPSD: with_imm("cmpsd", 64); return true;
        case ZYDIS_MNEMONIC_PSLLD: shift("pslld"); return true;
        case ZYDIS_MNEMONIC_PSRLD: shift("psrld"); return true;
        case ZYDIS_MNEMONIC_PSRAD: shift("psrad"); return true;
        case ZYDIS_MNEMONIC_PSLLQ: shift("psllq"); return true;
        case ZYDIS_MNEMONIC_PSRLQ: shift("psrlq"); return true;
        case ZYDIS_MNEMONIC_PSLLW: shift("psllw"); return true;
        case ZYDIS_MNEMONIC_PSRLW: shift("psrlw"); return true;
        case ZYDIS_MNEMONIC_PSRAW: shift("psraw"); return true;
        case ZYDIS_MNEMONIC_PSLLDQ:
            line(fmt("%s = sse::pslldq(%s, %u);", xmm(o[0]).c_str(), xmm(o[0]).c_str(),
                     (unsigned)(o[1].imm.value.u & 0xff)));
            return true;
        case ZYDIS_MNEMONIC_PSRLDQ:
            line(fmt("%s = sse::psrldq(%s, %u);", xmm(o[0]).c_str(), xmm(o[0]).c_str(),
                     (unsigned)(o[1].imm.value.u & 0xff)));
            return true;
        case ZYDIS_MNEMONIC_UCOMISS:
        case ZYDIS_MNEMONIC_COMISS:
        case ZYDIS_MNEMONIC_UCOMISD:
        case ZYDIS_MNEMONIC_COMISD: {
            const bool dbl = m == ZYDIS_MNEMONIC_UCOMISD || m == ZYDIS_MNEMONIC_COMISD;
            if (!(want & ALL)) return true;
            line(fmt("sse::Flags f = sse::ucomi(sse::%s(%s, 0), sse::%s(%s, 0));",
                     dbl ? "f64" : "f32", xmm(o[0]).c_str(), dbl ? "f64" : "f32",
                     xsrc(o[1], dbl ? 64 : 32).c_str()));
            if (want & ZF) line("zf = f.zf;");
            if (want & PF) line("pf = f.pf;");
            if (want & CF) line("cf = f.cf;");
            if (want & OF) line("of = false;");
            if (want & SF) line("sf = false;");
            return true;
        }
        case ZYDIS_MNEMONIC_CVTSI2SS:
        case ZYDIS_MNEMONIC_CVTSI2SD:
            line(fmt("%s = sse::%s(%s, (int32_t)%s);", xmm(o[0]).c_str(),
                     m == ZYDIS_MNEMONIC_CVTSI2SS ? "cvtsi2ss" : "cvtsi2sd", xmm(o[0]).c_str(),
                     read(o[1], 32).c_str()));
            return true;
        case ZYDIS_MNEMONIC_CVTTSS2SI:
        case ZYDIS_MNEMONIC_CVTSS2SI:
        case ZYDIS_MNEMONIC_CVTTSD2SI:
        case ZYDIS_MNEMONIC_CVTSD2SI: {
            const bool dbl = m == ZYDIS_MNEMONIC_CVTTSD2SI || m == ZYDIS_MNEMONIC_CVTSD2SI;
            const bool trunc = m == ZYDIS_MNEMONIC_CVTTSS2SI || m == ZYDIS_MNEMONIC_CVTTSD2SI;
            line(write(o[0], fmt("(uint32_t)sse::%s(sse::%s(%s, 0))", trunc ? "cvtt_i32" : "cvt_i32",
                                 dbl ? "f64" : "f32", xsrc(o[1], dbl ? 64 : 32).c_str())));
            return true;
        }
        case ZYDIS_MNEMONIC_MOVMSKPS:
        case ZYDIS_MNEMONIC_MOVMSKPD:
            line(write(o[0], fmt("sse::%s(%s)", m == ZYDIS_MNEMONIC_MOVMSKPS ? "movmskps" : "movmskpd",
                                 xmm(o[1]).c_str())));
            return true;
        case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVAPD:
        case ZYDIS_MNEMONIC_MOVUPD: case ZYDIS_MNEMONIC_MOVDQA: case ZYDIS_MNEMONIC_MOVDQU:
        case ZYDIS_MNEMONIC_MOVNTPS: case ZYDIS_MNEMONIC_MOVNTDQ:
            if (is_xmm(o[0])) line(fmt("%s = %s;", xmm(o[0]).c_str(), xsrc(o[1], 128).c_str()));
            else line(fmt("sse::st128(M, %s, %s);", ea(o[0]).c_str(), xmm(o[1]).c_str()));
            return true;
        case ZYDIS_MNEMONIC_MOVSS:
        case ZYDIS_MNEMONIC_MOVSD: {
            const bool dbl = m == ZYDIS_MNEMONIC_MOVSD;
            const char* lane = dbl ? "64" : "32";
            if (is_xmm(o[0]) && is_xmm(o[1]))  // register form merges the low lane
                line(fmt("sse::set%s(%s, 0, sse::u%s(%s, 0));", lane, xmm(o[0]).c_str(), lane,
                         xmm(o[1]).c_str()));
            else if (is_xmm(o[0]))  // load zeroes the rest
                line(fmt("%s = %s;", xmm(o[0]).c_str(), xsrc(o[1], dbl ? 64 : 32).c_str()));
            else
                line(fmt("wr%s(M, %s, sse::u%s(%s, 0));", lane, ea(o[0]).c_str(), lane,
                         xmm(o[1]).c_str()));
            return true;
        }
        case ZYDIS_MNEMONIC_MOVD:
            if (is_xmm(o[0])) line(fmt("%s = sse::from32(%s);", xmm(o[0]).c_str(), read(o[1], 32).c_str()));
            else line(write(o[0], fmt("sse::u32(%s, 0)", xmm(o[1]).c_str())));
            return true;
        case ZYDIS_MNEMONIC_MOVQ:
            if (is_xmm(o[0]))
                line(fmt("%s = sse::from64(sse::u64(%s, 0));", xmm(o[0]).c_str(),
                         xsrc(o[1], 64).c_str()));
            else line(fmt("wr64(M, %s, sse::u64(%s, 0));", ea(o[0]).c_str(), xmm(o[1]).c_str()));
            return true;
        case ZYDIS_MNEMONIC_MOVHPS:
        case ZYDIS_MNEMONIC_MOVHPD:
            if (is_xmm(o[0])) line(fmt("sse::set64(%s, 1, rd64(M, %s));", xmm(o[0]).c_str(), ea(o[1]).c_str()));
            else line(fmt("wr64(M, %s, sse::u64(%s, 1));", ea(o[0]).c_str(), xmm(o[1]).c_str()));
            return true;
        case ZYDIS_MNEMONIC_MOVLPS:
        case ZYDIS_MNEMONIC_MOVLPD:
            if (is_xmm(o[0])) line(fmt("sse::set64(%s, 0, rd64(M, %s));", xmm(o[0]).c_str(), ea(o[1]).c_str()));
            else line(fmt("wr64(M, %s, sse::u64(%s, 0));", ea(o[0]).c_str(), xmm(o[1]).c_str()));
            return true;
        default:
            die("unsupported SSE instruction at %08x: %s", i.addr, i.text.c_str());
        }
    }

    // ---- x87 runs ----
    // Between labels, jumps and calls the x87 stack lives in the locals x0-x7
    // (x87::V), one per physical register relative to TOP where the run began
    // (the local xt): what a register is at each instruction is known here, so
    // the C++ compiler sees plain values. A run loads the registers it reads
    // before writing them, and writes back what it changed when it ends.
    struct Run {
        enum Slot : uint8_t { Unknown, Clean, Dirty, Empty };
        bool active = false, used = false;
        int top = 0;  // relative to xt
        Slot slot[8] = {};
    } run_;
    bool in_run() const { return run_.active; }
    bool used_runs() const { return run_.used; }

    void end_run() {
        if (!run_.active) return;
        unsigned set = 0, clear = 0;
        for (int k = 0; k < 8; k++) {
            if (run_.slot[k] == Run::Dirty) {
                line(fmt("x87::store(c.fpu, xt + %d, x%d);", k, k));
                set |= 1u << k;
            } else if (run_.slot[k] == Run::Empty) {
                clear |= 1u << k;
            }
        }
        if (set || clear || (run_.top & 7)) line(fmt("x87::finish(c.fpu, xt + %d, xt, 0x%02x, 0x%02x);", run_.top & 7, set, clear));
        run_ = Run{false, true, 0, {}};
    }
    // The local holding ST(i), loaded if this is its first use.
    std::string run_get(int i) {
        const int k = (run_.top + i) & 7;
        if (run_.slot[k] == Run::Empty) return "x87::kIndefiniteV";
        if (run_.slot[k] == Run::Unknown) {
            line(fmt("x%d = x87::load(c.fpu, xt + %d);", k, k));
            run_.slot[k] = Run::Clean;
        }
        return fmt("x%d", k);
    }
    void run_set(int i, const std::string& v) {
        const int k = (run_.top + i) & 7;
        line(fmt("x%d = %s;", k, v.c_str()));
        run_.slot[k] = Run::Dirty;
    }
    void run_push(const std::string& v) {
        run_.top--;
        run_set(0, v);
    }
    void run_pop() {
        run_.slot[run_.top & 7] = Run::Empty;
        run_.top++;
    }
    std::string run_source(const ZydisDecodedOperand& op, bool integer) {
        const std::string v = fp_source(op, integer);
        if (op.size == 80) return "x87::to_v(" + v + ")";
        return v.substr(0, v.find('(')) + "_v" + v.substr(v.find('('));
    }
    static bool run_supports(const Insn& i) {
        switch (i.in.mnemonic) {
        case ZYDIS_MNEMONIC_FWAIT: case ZYDIS_MNEMONIC_FNOP: case ZYDIS_MNEMONIC_FNCLEX:
        case ZYDIS_MNEMONIC_FLD: case ZYDIS_MNEMONIC_FILD: case ZYDIS_MNEMONIC_FLDZ: case ZYDIS_MNEMONIC_FLD1:
        case ZYDIS_MNEMONIC_FLDPI: case ZYDIS_MNEMONIC_FLDL2E: case ZYDIS_MNEMONIC_FLDL2T:
        case ZYDIS_MNEMONIC_FLDLG2: case ZYDIS_MNEMONIC_FLDLN2:
        case ZYDIS_MNEMONIC_FST: case ZYDIS_MNEMONIC_FSTP:
        case ZYDIS_MNEMONIC_FIST: case ZYDIS_MNEMONIC_FISTP: case ZYDIS_MNEMONIC_FISTTP:
        case ZYDIS_MNEMONIC_FXCH: case ZYDIS_MNEMONIC_FCHS: case ZYDIS_MNEMONIC_FABS: case ZYDIS_MNEMONIC_FSQRT:
        case ZYDIS_MNEMONIC_FLDCW: case ZYDIS_MNEMONIC_FNSTCW: case ZYDIS_MNEMONIC_FNSTSW:
        case ZYDIS_MNEMONIC_FCOM: case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FUCOM: case ZYDIS_MNEMONIC_FUCOMP: case ZYDIS_MNEMONIC_FUCOMPP:
        case ZYDIS_MNEMONIC_FICOM: case ZYDIS_MNEMONIC_FICOMP: case ZYDIS_MNEMONIC_FTST:
        case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FUCOMIP:
        case ZYDIS_MNEMONIC_FADD: case ZYDIS_MNEMONIC_FADDP: case ZYDIS_MNEMONIC_FIADD:
        case ZYDIS_MNEMONIC_FSUB: case ZYDIS_MNEMONIC_FSUBP: case ZYDIS_MNEMONIC_FISUB:
        case ZYDIS_MNEMONIC_FSUBR: case ZYDIS_MNEMONIC_FSUBRP: case ZYDIS_MNEMONIC_FISUBR:
        case ZYDIS_MNEMONIC_FMUL: case ZYDIS_MNEMONIC_FMULP: case ZYDIS_MNEMONIC_FIMUL:
        case ZYDIS_MNEMONIC_FDIV: case ZYDIS_MNEMONIC_FDIVP: case ZYDIS_MNEMONIC_FIDIV:
        case ZYDIS_MNEMONIC_FDIVR: case ZYDIS_MNEMONIC_FDIVRP: case ZYDIS_MNEMONIC_FIDIVR:
            return true;
        default:
            return false;
        }
    }
    // The instruction inside a run (starting one if needed).
    void x87_in_run(const Insn& i) {
        if (!run_.active) {
            run_ = Run{true, true, 0, {}};
            line("xt = c.fpu.top;");
        }
        const auto m = i.in.mnemonic;
        const auto* o = i.ops;
        const unsigned n = i.in.operand_count_visible;
        const bool mem = n >= 1 && o[0].type == ZYDIS_OPERAND_TYPE_MEMORY;
        auto constant = [&](const char* k) { run_push(fmt("x87::to_v(x87::%s)", k)); };
        // The operand other than ST0, for the comparisons.
        auto other = [&] {
            for (unsigned q = 0; q < n; q++)
                if (o[q].type == ZYDIS_OPERAND_TYPE_REGISTER && sti(o[q]) != 0) return sti(o[q]);
            return 1;
        };
        switch (m) {
        case ZYDIS_MNEMONIC_FWAIT: case ZYDIS_MNEMONIC_FNOP: case ZYDIS_MNEMONIC_FNCLEX: return;
        case ZYDIS_MNEMONIC_FLD:
            if (mem) run_push(run_source(o[0], false));
            else run_push(run_get(sti(o[0])));
            return;
        case ZYDIS_MNEMONIC_FILD: run_push(run_source(o[0], true)); return;
        case ZYDIS_MNEMONIC_FLDZ: constant("kZero"); return;
        case ZYDIS_MNEMONIC_FLD1: constant("kOne"); return;
        case ZYDIS_MNEMONIC_FLDPI: constant("kPi"); return;
        case ZYDIS_MNEMONIC_FLDL2E: constant("kL2e"); return;
        case ZYDIS_MNEMONIC_FLDL2T: constant("kL2t"); return;
        case ZYDIS_MNEMONIC_FLDLG2: constant("kLg2"); return;
        case ZYDIS_MNEMONIC_FLDLN2: constant("kLn2"); return;
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP:
            if (mem) {
                const std::string v = run_get(0), a = ea(o[0]);
                if (o[0].size == 80) line(fmt("wr80(M, %s, x87::of_v(%s));", a.c_str(), v.c_str()));
                else if (o[0].size == 32 || o[0].size == 64)
                    line(fmt("wr%u(M, %s, x87::to_f%u_v(c.fpu, %s));", o[0].size, a.c_str(), o[0].size, v.c_str()));
                else die("unsupported fst size %u at %08x", o[0].size, i.addr);
            } else if (sti(o[0]) != 0) {
                const std::string v = run_get(0);
                run_set(sti(o[0]), v);
            } else {
                run_set(0, run_get(0));  // an empty ST0 becomes the indefinite, as x87::set leaves it
            }
            if (m == ZYDIS_MNEMONIC_FSTP) run_pop();
            return;
        case ZYDIS_MNEMONIC_FIST:
        case ZYDIS_MNEMONIC_FISTP:
        case ZYDIS_MNEMONIC_FISTTP: {
            const unsigned w = o[0].size;
            if (w != 16 && w != 32 && w != 64) die("unsupported fist size %u at %08x", w, i.addr);
            const std::string v = run_get(0);
            line(fmt("int64_t v = x87::to_int_v(c.fpu, %s, %u, %s);", v.c_str(), w, m == ZYDIS_MNEMONIC_FISTTP ? "true" : "false"));
            line(fmt("wr%u(M, %s, (uint%u_t)v);", w, ea(o[0]).c_str(), w));
            if (m != ZYDIS_MNEMONIC_FIST) run_pop();
            return;
        }
        case ZYDIS_MNEMONIC_FXCH: {
            const int k = n ? sti(o[0]) : 1;
            const std::string a = run_get(0), b = run_get(k);
            line(fmt("x87::V a = %s, b = %s;", a.c_str(), b.c_str()));
            run_set(0, "b"), run_set(k, "a");
            return;
        }
        case ZYDIS_MNEMONIC_FCHS: run_set(0, "x87::chs_v(" + run_get(0) + ")"); return;
        case ZYDIS_MNEMONIC_FABS: run_set(0, "x87::abs_v(" + run_get(0) + ")"); return;
        case ZYDIS_MNEMONIC_FSQRT: run_set(0, "x87::to_v(x87::sqrt(c.fpu, x87::of_v(" + run_get(0) + ")))"); return;
        case ZYDIS_MNEMONIC_FLDCW: line(fmt("c.fpu.cw = rd16(M, %s);", ea(o[0]).c_str())); return;
        case ZYDIS_MNEMONIC_FNSTCW: line(fmt("wr16(M, %s, c.fpu.cw);", ea(o[0]).c_str())); return;
        case ZYDIS_MNEMONIC_FNSTSW: {
            const std::string v = fmt("x87::status_at(c.fpu, xt + %d)", run_.top & 7);
            if (mem) line(fmt("wr16(M, %s, %s);", ea(o[0]).c_str(), v.c_str()));
            else line(fmt("c.eax = (c.eax & ~0xffffu) | %s;", v.c_str()));
            return;
        }
        case ZYDIS_MNEMONIC_FCOM: case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FUCOM: case ZYDIS_MNEMONIC_FUCOMP: case ZYDIS_MNEMONIC_FUCOMPP:
        case ZYDIS_MNEMONIC_FICOM: case ZYDIS_MNEMONIC_FICOMP: case ZYDIS_MNEMONIC_FTST: {
            const std::string a = run_get(0);
            const std::string b = m == ZYDIS_MNEMONIC_FTST ? "x87::to_v(x87::kZero)"
                                  : mem ? run_source(o[0], m == ZYDIS_MNEMONIC_FICOM || m == ZYDIS_MNEMONIC_FICOMP)
                                        : run_get(other());
            line(fmt("x87::set_compare(c.fpu, x87::compare_v(%s, %s));", a.c_str(), b.c_str()));
            const int pops = m == ZYDIS_MNEMONIC_FCOMPP || m == ZYDIS_MNEMONIC_FUCOMPP ? 2
                             : m == ZYDIS_MNEMONIC_FCOMP || m == ZYDIS_MNEMONIC_FUCOMP || m == ZYDIS_MNEMONIC_FICOMP ? 1 : 0;
            for (int k = 0; k < pops; k++) run_pop();
            return;
        }
        case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FUCOMIP:
            if (want_ & ALL) {
                const std::string a = run_get(0), b = run_get(other());
                line(fmt("const int r = x87::compare_v(%s, %s);", a.c_str(), b.c_str()));
                if (want_ & ZF) line("zf = r == 0 || r == 2;");
                if (want_ & PF) line("pf = r == 2;");
                if (want_ & CF) line("cf = r == -1 || r == 2;");
                if (want_ & OF) line("of = false;");
                if (want_ & SF) line("sf = false;");
            }
            if (m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) run_pop();
            return;
        default:
            break;
        }
        const char* op = nullptr;
        bool reverse = false, popping = false, integer = false;
        switch (m) {
        case ZYDIS_MNEMONIC_FADDP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FADD: op = "add"; break;
        case ZYDIS_MNEMONIC_FIADD: op = "add"; integer = true; break;
        case ZYDIS_MNEMONIC_FSUBP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FSUB: op = "sub"; break;
        case ZYDIS_MNEMONIC_FISUB: op = "sub"; integer = true; break;
        case ZYDIS_MNEMONIC_FSUBRP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FSUBR: op = "sub"; reverse = true; break;
        case ZYDIS_MNEMONIC_FISUBR: op = "sub"; reverse = true; integer = true; break;
        case ZYDIS_MNEMONIC_FMULP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FMUL: op = "mul"; break;
        case ZYDIS_MNEMONIC_FIMUL: op = "mul"; integer = true; break;
        case ZYDIS_MNEMONIC_FDIVP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FDIV: op = "div"; break;
        case ZYDIS_MNEMONIC_FIDIV: op = "div"; integer = true; break;
        case ZYDIS_MNEMONIC_FDIVRP: popping = true; [[fallthrough]];
        case ZYDIS_MNEMONIC_FDIVR: op = "div"; reverse = true; break;
        case ZYDIS_MNEMONIC_FIDIVR: op = "div"; reverse = true; integer = true; break;
        default: die("unsupported x87 instruction at %08x: %s", i.addr, i.text.c_str());
        }
        int dst = 0;
        std::string a, b;
        if (mem) {
            a = run_get(0), b = run_source(o[0], integer);
        } else {
            int src = 0;
            if (n >= 2) dst = sti(o[0]), src = sti(o[1]);
            else if (popping) dst = 1;
            else die("unsupported x87 form at %08x: %s", i.addr, i.text.c_str());
            a = run_get(dst), b = run_get(src);
        }
        if (reverse) std::swap(a, b);
        run_set(dst, fmt("x87::%s_v(c.fpu, %s, %s)", op, a.c_str(), b.c_str()));
        if (popping) run_pop();
    }
    // One instruction of a function, inside a run where possible.
    void insn_in_function(const Insn& i) {
        if (is_x87(i.in.mnemonic) && run_supports(i)) {
            want_ = (i.def | i.may_def) & i.live_out;
            return x87_in_run(i);
        }
        if (run_.active) {
            // Anything that leaves the straight line or uses the Context's FPU ends the run.
            std::string code;
            std::string* const out = out_;
            out_ = &code;
            insn(i);
            out_ = out;
            if (i.xfer != Xfer::None || !i.falls_through || code.find("c.fpu") != std::string::npos ||
                code.find("(c)") != std::string::npos || is_jcc(i.in.mnemonic) || is_loop(i.in.mnemonic))
                end_run();
            *out_ += code;
            return;
        }
        insn(i);
    }

    void insn(const Insn& i) {
        want_ = (i.def | i.may_def) & i.live_out;
        if (is_x87(i.in.mnemonic)) return x87(i);
        if (is_sse(i.in.mnemonic) && sse(i, (i.def | i.may_def) & i.live_out)) return;
        switch (i.in.mnemonic) {
        case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
        case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
        case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
        case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
        case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
            return string_op(i, (i.def | i.may_def) & i.live_out);
        default:
            break;
        }
        const auto m = i.in.mnemonic;
        const auto* o = i.ops;
        const unsigned n = i.in.operand_count_visible;
        const uint8_t want = (i.def | i.may_def) & i.live_out;
        const unsigned w = n ? o[0].size : 32;
        const char* T = n && o[0].size ? ctype(o[0].size) : "uint32_t";
        Cond cond;

        switch (i.xfer) {
        case Xfer::CallNext:
            push_return(i);
            return;
        case Xfer::Call:
        case Xfer::CallImport:
            push_return(i);
            line(callee(i.target, i.xfer == Xfer::CallImport));
            return;
        case Xfer::CallIndirect:
            line(fmt("uint32_t t = %s;", read(o[0], 32).c_str()));
            push_return(i);
            line("call_indirect(c, t);");
            return;
        case Xfer::TailCall:
        case Xfer::TailImport:
            if (i.xfer == Xfer::TailCall && reads_flags(i.target)) store_flags();
            line(callee(i.target, i.xfer == Xfer::TailImport));
            line("return;");
            return;
        case Xfer::JumpTable: {
            // The target is computed as the original code does, then matched
            // against the table's labels.
            line(fmt("uint32_t t = %s;", read(o[0], 32).c_str()));
            line("switch (t) {");
            for (uint32_t t : i.cases) {
                if (fn_->insns.count(t)) {
                    line(fmt("case 0x%08xu: goto L_%08x;", t, t));
                } else if (image_ && image_->is_pe() && image_->function_at(t)) {
                    // PE: an entry at another function's start runs it.
                    line(fmt("case 0x%08xu:", t));
                    if (reads_flags(t)) store_flags();
                    line(callee(t, false));
                    line("return;");
                }
            }
            line(fmt("default: fatal(\"jump table at %08x: target %%08x is not in the table\", t);",
                     i.addr));
            line("}");
            return;
        }
        case Xfer::JumpIndirect:
            // Treated as a tail call through a pointer (e.g. a virtual call as the
            // last action). A target that is not a known function, such as a
            // switch-table label, stops in call_indirect with its address.
            line(fmt("uint32_t t = %s;", read(o[0], 32).c_str()));
            line("call_indirect(c, t);");
            line("return;");
            return;
        default:
            break;
        }

        switch (m) {
        case ZYDIS_MNEMONIC_NOP:
            return;
        case ZYDIS_MNEMONIC_MOV:
            line(write(o[0], read(o[1], w)));
            return;
        case ZYDIS_MNEMONIC_MOVZX:
            line(write(o[0], fmt("(%s)%s", T, read(o[1]).c_str())));
            return;
        case ZYDIS_MNEMONIC_MOVSX: {
            const char* S = o[1].size == 8 ? "int8_t" : "int16_t";
            line(write(o[0], fmt("(%s)(int32_t)(%s)%s", T, S, read(o[1]).c_str())));
            return;
        }
        case ZYDIS_MNEMONIC_LEA:
            line(write(o[0], ea(o[1])));
            return;
        case ZYDIS_MNEMONIC_PUSH:
            line(fmt("uint32_t v = %s;", read(o[0], 32).c_str()));
            line("c.esp -= 4;");
            line("wr32(M, c.esp, v);");
            return;
        case ZYDIS_MNEMONIC_POP:
            if (o[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                ZydisRegisterGetClass(o[0].reg.value) == ZYDIS_REGCLASS_SEGMENT)
                die("pop to a segment register at %08x", i.addr);
            // A memory destination is addressed with esp already incremented.
            line("uint32_t v = rd32(M, c.esp);");
            line("c.esp += 4;");
            line(write(o[0], "v"));
            return;
        case ZYDIS_MNEMONIC_XLAT:
            line("c.eax = (c.eax & ~0xffu) | rd8(M, c.ebx + (c.eax & 0xffu));");
            return;
        case ZYDIS_MNEMONIC_LEAVE:
            line("c.esp = c.ebp;");
            line("c.ebp = rd32(M, c.esp);");
            line("c.esp += 4;");
            return;
        case ZYDIS_MNEMONIC_RET:
            line(fmt("c.esp += %u;", 4 + (n ? (unsigned)o[0].imm.value.u : 0)));
            line("return;");
            return;
        case ZYDIS_MNEMONIC_JMP:
            line(fmt("goto L_%08x;", i.target));
            return;
        case ZYDIS_MNEMONIC_NOT:
            line(write(o[0], fmt("(%s)~%s", T, read(o[0]).c_str())));
            return;
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_ADC:
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_SBB:
        case ZYDIS_MNEMONIC_CMP: {
            const bool add = m == ZYDIS_MNEMONIC_ADD || m == ZYDIS_MNEMONIC_ADC;
            const bool carry_in = m == ZYDIS_MNEMONIC_ADC || m == ZYDIS_MNEMONIC_SBB;
            const bool locked = i.in.attributes & ZYDIS_ATTRIB_HAS_LOCK;
            if (locked && (carry_in || o[0].type != ZYDIS_OPERAND_TYPE_MEMORY))
                die("unsupported locked form at %08x: %s", i.addr, i.text.c_str());
            line(fmt("%s b = %s;", T, read(o[1], w).c_str()));
            if (locked)
                line(fmt("%s a = atomic_rmw<%s>(M, %s, b, %s);", T, T, ea(o[0]).c_str(),
                         add ? "kAtomicAdd" : "kAtomicSub"));
            else
                line(fmt("%s a = %s;", T, read(o[0]).c_str()));
            line(fmt("uint32_t ci = %s;", carry_in ? "cf" : "0"));
            line(fmt("%s r = (%s)(a %c b %c ci);", T, T, add ? '+' : '-', add ? '+' : '-'));
            if (m != ZYDIS_MNEMONIC_CMP && !locked) line(write(o[0], "r"));
            if (want & CF)
                line(add ? fmt("cf = (((uint64_t)a + b + ci) >> %u) & 1;", w)
                         : "cf = (uint64_t)a < (uint64_t)b + ci;");
            if (want & OF)
                line(add ? fmt("of = (((a ^ r) & (b ^ r)) >> %u) & 1;", w - 1)
                         : fmt("of = (((a ^ b) & (a ^ r)) >> %u) & 1;", w - 1));
            szp(w, want);
            return;
        }
        case ZYDIS_MNEMONIC_AND:
        case ZYDIS_MNEMONIC_OR:
        case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_TEST: {
            const char op = m == ZYDIS_MNEMONIC_OR ? '|' : m == ZYDIS_MNEMONIC_XOR ? '^' : '&';
            if (i.in.attributes & ZYDIS_ATTRIB_HAS_LOCK) {
                if (o[0].type != ZYDIS_OPERAND_TYPE_MEMORY) die("locked form at %08x", i.addr);
                line(fmt("%s b = %s;", T, read(o[1], w).c_str()));
                line(fmt("%s a = atomic_rmw<%s>(M, %s, b, %s);", T, T, ea(o[0]).c_str(),
                         op == '|' ? "kAtomicOr" : op == '^' ? "kAtomicXor" : "kAtomicAnd"));
                line(fmt("%s r = (%s)(a %c b);", T, T, op));
            } else {
                line(fmt("%s r = (%s)(%s %c %s);", T, T, read(o[0]).c_str(), op,
                         read(o[1], w).c_str()));
                if (m != ZYDIS_MNEMONIC_TEST) line(write(o[0], "r"));
            }
            if (want & CF) line("cf = false;");
            if (want & OF) line("of = false;");
            szp(w, want);
            return;
        }
        case ZYDIS_MNEMONIC_INC:
        case ZYDIS_MNEMONIC_DEC: {
            const bool inc = m == ZYDIS_MNEMONIC_INC;
            if (i.in.attributes & ZYDIS_ATTRIB_HAS_LOCK) {
                if (o[0].type != ZYDIS_OPERAND_TYPE_MEMORY) die("locked form at %08x", i.addr);
                line(fmt("%s a = atomic_rmw<%s>(M, %s, (%s)1, %s);", T, T, ea(o[0]).c_str(), T,
                         inc ? "kAtomicAdd" : "kAtomicSub"));
                line(fmt("%s r = (%s)(a %c 1);", T, T, inc ? '+' : '-'));
            } else {
                line(fmt("%s a = %s;", T, read(o[0]).c_str()));
                line(fmt("%s r = (%s)(a %c 1);", T, T, inc ? '+' : '-'));
                line(write(o[0], "r"));
            }
            if (want & OF)
                line(fmt("of = %s == (%s)0x%xu;", inc ? "r" : "a", T, 1u << (w - 1)));
            szp(w, want);
            return;
        }
        case ZYDIS_MNEMONIC_NEG:
            line(fmt("%s a = %s;", T, read(o[0]).c_str()));
            line(fmt("%s r = (%s)(0u - a);", T, T));
            line(write(o[0], "r"));
            if (want & CF) line("cf = a != 0;");
            if (want & OF) line(fmt("of = a == (%s)0x%xu;", T, 1u << (w - 1)));
            szp(w, want);
            return;
        case ZYDIS_MNEMONIC_MUL:
        case ZYDIS_MNEMONIC_IMUL: {
            const bool sgn = m == ZYDIS_MNEMONIC_IMUL;
            if (n == 1 && w != 32) {
                // ax = al * src8, or dx:ax = ax * src16.
                const char* U = w == 8 ? "uint8_t" : "uint16_t";
                const char* S = w == 8 ? "int8_t" : "int16_t";
                if (sgn) line(fmt("int32_t p = (int32_t)(%s)c.eax * (int32_t)(%s)%s;", S, S, read(o[0]).c_str()));
                else line(fmt("int32_t p = (int32_t)((uint32_t)(%s)c.eax * (uint32_t)%s);", U, read(o[0]).c_str()));
                if (w == 8) {
                    line("c.eax = (c.eax & ~0xffffu) | ((uint32_t)p & 0xffffu);");
                    if (want & (CF | OF))
                        line(sgn ? "cf = of = p != (int32_t)(int8_t)p;" : "cf = of = ((uint32_t)p >> 8 & 0xff) != 0;");
                } else {
                    line("c.eax = (c.eax & ~0xffffu) | ((uint32_t)p & 0xffffu);");
                    line("c.edx = (c.edx & ~0xffffu) | ((uint32_t)p >> 16 & 0xffffu);");
                    if (want & (CF | OF))
                        line(sgn ? "cf = of = p != (int32_t)(int16_t)p;" : "cf = of = ((uint32_t)p >> 16) != 0;");
                }
                if (want & (ZF | SF | PF)) {
                    line(fmt("%s r = (%s)p;", U, U));
                    szp(w, want);
                }
                return;
            }
            if (n == 1) {
                // edx:eax = eax * src.
                if (sgn) line(fmt("int64_t p = (int64_t)(int32_t)c.eax * (int32_t)%s;",
                                  read(o[0]).c_str()));
                else line(fmt("uint64_t p = (uint64_t)c.eax * %s;", read(o[0]).c_str()));
                line("c.eax = (uint32_t)p;");
                line("c.edx = (uint32_t)((uint64_t)p >> 32);");
                if (want & (CF | OF))
                    line(sgn ? "cf = of = p != (int64_t)(int32_t)p;" : "cf = of = c.edx != 0;");
                if (want & (ZF | SF | PF)) {
                    line("uint32_t r = c.eax;");
                    szp(32, want);
                }
                return;
            }
            if (!sgn) die("multi-operand mul at %08x", i.addr);
            // imul dst, src  /  imul dst, src, imm: truncated signed product.
            const char* S = w == 16 ? "int16_t" : "int32_t";
            const std::string x = n == 2 ? read(o[0]) : read(o[1]);
            const std::string y = n == 2 ? read(o[1], w) : read(o[2], w);
            line(fmt("int64_t p = (int64_t)(%s)%s * (int64_t)(%s)%s;", S, x.c_str(), S, y.c_str()));
            line(fmt("%s r = (%s)p;", T, T));
            line(write(o[0], "r"));
            if (want & (CF | OF)) line(fmt("cf = of = p != (int64_t)(%s)r;", S));
            szp(w, want);
            return;
        }
        case ZYDIS_MNEMONIC_DIV:
        case ZYDIS_MNEMONIC_IDIV: {
            // edx:eax / src -> quotient in eax, remainder in edx (ax / src8 ->
            // al, ah; dx:ax / src16 -> ax, dx). x86 raises #DE on a zero divisor
            // or an overflowing quotient.
            if (w != 32) {
                const bool sg = m == ZYDIS_MNEMONIC_IDIV;
                line(fmt("int32_t d = (int32_t)(%s)%s;", sg ? (w == 8 ? "int8_t" : "int16_t")
                                                             : (w == 8 ? "uint8_t" : "uint16_t"),
                         read(o[0]).c_str()));
                line(fmt("if (d == 0) fatal(\"division by zero at %08x\");", i.addr));
                if (w == 8)
                    line(sg ? "int32_t n = (int16_t)c.eax;" : "int32_t n = (int32_t)(c.eax & 0xffffu);");
                else
                    line(sg ? "int32_t n = (int32_t)((c.edx & 0xffffu) << 16 | (c.eax & 0xffffu));"
                            : "int64_t n = (int64_t)((c.edx & 0xffffu) << 16 | (c.eax & 0xffffu));");
                line("int64_t q = (int64_t)n / d, rm = (int64_t)n % d;");
                const long lo = sg ? -(1L << (w - 1)) : 0, hi = sg ? (1L << (w - 1)) - 1 : (1L << w) - 1;
                line(fmt("if (q < %ld || q > %ld) fatal(\"division overflow at %08x\");", lo, hi, i.addr));
                if (w == 8) line("c.eax = (c.eax & ~0xffffu) | ((uint32_t)q & 0xffu) | ((uint32_t)rm & 0xffu) << 8;");
                else {
                    line("c.eax = (c.eax & ~0xffffu) | ((uint32_t)q & 0xffffu);");
                    line("c.edx = (c.edx & ~0xffffu) | ((uint32_t)rm & 0xffffu);");
                }
                return;
            }
            line(fmt("uint32_t d = %s;", read(o[0]).c_str()));
            line(fmt("if (d == 0) fatal(\"division by zero at %08x\");", i.addr));
            line("uint64_t n = (uint64_t)c.edx << 32 | c.eax;");
            if (m == ZYDIS_MNEMONIC_DIV) {
                line("uint64_t q = n / d;");
                line(fmt("if (q >> 32) fatal(\"division overflow at %08x\");", i.addr));
                line("c.eax = (uint32_t)q;");
                line("c.edx = (uint32_t)(n % d);");
            } else {
                line("int64_t sn = (int64_t)n, sd = (int32_t)d;");
                line("if (sn == INT64_MIN && sd == -1) fatal(\"division overflow\");");
                line("int64_t q = sn / sd;");
                line(fmt("if (q != (int32_t)q) fatal(\"division overflow at %08x\");", i.addr));
                line("c.eax = (uint32_t)q;");
                line("c.edx = (uint32_t)(sn % sd);");
            }
            return;
        }
        case ZYDIS_MNEMONIC_SHL:
        case ZYDIS_MNEMONIC_SHR:
        case ZYDIS_MNEMONIC_SAR: {
            line(fmt("%s a = %s;", T, read(o[0]).c_str()));
            line(fmt("uint32_t n = (uint32_t)%s & 31;", read(o[1]).c_str()));
            line("if (n) {");
            if (m == ZYDIS_MNEMONIC_SHL) {
                line(fmt("    %s r = (%s)((uint32_t)a << n);", T, T));
                if (want & (CF | OF))
                    line(fmt("    cf = n <= %u ? ((uint32_t)a >> (%u - n)) & 1 : 0;", w, w));
                if (want & OF) line(fmt("    of = ((r >> %u) & 1) ^ cf;", w - 1));
            } else if (m == ZYDIS_MNEMONIC_SHR) {
                line(fmt("    %s r = (%s)((uint32_t)a >> n);", T, T));
                if (want & CF) line("    cf = ((uint32_t)a >> (n - 1)) & 1;");
                if (want & OF) line(fmt("    of = (a >> %u) & 1;", w - 1));
            } else {
                const char* S = w == 8 ? "int8_t" : w == 16 ? "int16_t" : "int32_t";
                line(fmt("    uint32_t k = n < %u ? n : %u;", w, w - 1));
                line(fmt("    %s r = (%s)((int32_t)(%s)a >> k);", T, T, S));
                if (want & CF)
                    line(fmt("    cf = ((int32_t)(%s)a >> (n - 1 < 31 ? n - 1 : 31)) & 1;", S));
                if (want & OF) line("    of = false;");
            }
            line("    " + write(o[0], "r"));
            szp(w, want, "    ");
            line("}");
            return;
        }
        case ZYDIS_MNEMONIC_CWDE:
            line("c.eax = (uint32_t)(int32_t)(int16_t)c.eax;");
            return;
        case ZYDIS_MNEMONIC_CBW:
            line("c.eax = (c.eax & ~0xffffu) | (uint16_t)(int16_t)(int8_t)c.eax;");
            return;
        case ZYDIS_MNEMONIC_CDQ:
            line("c.edx = (uint32_t)((int32_t)c.eax >> 31);");
            return;
        case ZYDIS_MNEMONIC_CWD:
            line("c.edx = (c.edx & ~0xffffu) | ((int16_t)c.eax < 0 ? 0xffffu : 0u);");
            return;
        case ZYDIS_MNEMONIC_ROL:
        case ZYDIS_MNEMONIC_ROR: {
            const bool left = m == ZYDIS_MNEMONIC_ROL;
            line(fmt("%s a = %s;", T, read(o[0]).c_str()));
            line(fmt("uint32_t n = (uint32_t)%s & 31;", read(o[1]).c_str()));
            line("if (n) {");
            line(fmt("    uint32_t k = n %% %u;", w));
            line(fmt("    %s r = k ? (%s)(%s) : a;", T, T,
                     left ? fmt("(uint32_t)a << k | (uint32_t)a >> (%u - k)", w).c_str()
                          : fmt("(uint32_t)a >> k | (uint32_t)a << (%u - k)", w).c_str()));
            line("    " + write(o[0], "r"));
            if (left) {
                if (want & (CF | OF)) line("    cf = r & 1;");
                if (want & OF) line(fmt("    of = ((r >> %u) & 1) ^ cf;", w - 1));
            } else {
                if (want & CF) line(fmt("    cf = (r >> %u) & 1;", w - 1));
                if (want & OF) line(fmt("    of = ((r >> %u) ^ (r >> %u)) & 1;", w - 1, w - 2));
            }
            line("}");
            return;
        }
        case ZYDIS_MNEMONIC_SHLD:
        case ZYDIS_MNEMONIC_SHRD: {
            if (w != 32) die("16-bit %s at %08x", m == ZYDIS_MNEMONIC_SHLD ? "shld" : "shrd", i.addr);
            const bool left = m == ZYDIS_MNEMONIC_SHLD;
            line(fmt("uint32_t a = %s, s = %s;", read(o[0]).c_str(), read(o[1]).c_str()));
            line(fmt("uint32_t n = (uint32_t)%s & 31;", read(o[2]).c_str()));
            line("if (n) {");
            line(left ? "    uint32_t r = a << n | s >> (32 - n);" : "    uint32_t r = a >> n | s << (32 - n);");
            line("    " + write(o[0], "r"));
            if (want & CF) line(left ? "    cf = (a >> (32 - n)) & 1;" : "    cf = (a >> (n - 1)) & 1;");
            if (want & OF) line("    of = ((r ^ a) >> 31) & 1;");
            szp(32, want, "    ");
            line("}");
            return;
        }
        case ZYDIS_MNEMONIC_XCHG:
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY || o[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                // xchg with memory is always atomic on x86.
                const auto& mo = o[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? o[0] : o[1];
                const auto& ro = o[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? o[1] : o[0];
                line(fmt("%s old = atomic_rmw<%s>(M, %s, %s, kAtomicXchg);", T, T, ea(mo).c_str(),
                         read(ro).c_str()));
                line(write(ro, "old"));
            } else {
                line(fmt("%s a = %s, b = %s;", T, read(o[0]).c_str(), read(o[1]).c_str()));
                line(write(o[0], "b"));
                line(write(o[1], "a"));
            }
            return;
        case ZYDIS_MNEMONIC_XADD: {
            const bool locked = i.in.attributes & ZYDIS_ATTRIB_HAS_LOCK;
            line(fmt("%s b = %s;", T, read(o[1]).c_str()));
            if (locked) {
                if (o[0].type != ZYDIS_OPERAND_TYPE_MEMORY) die("locked xadd at %08x", i.addr);
                line(fmt("%s a = atomic_rmw<%s>(M, %s, b, kAtomicAdd);", T, T, ea(o[0]).c_str()));
            } else {
                line(fmt("%s a = %s;", T, read(o[0]).c_str()));
            }
            line(fmt("%s r = (%s)(a + b);", T, T));
            line(write(o[1], "a"));
            if (!locked) line(write(o[0], "r"));
            if (want & CF) line(fmt("cf = (((uint64_t)a + b) >> %u) & 1;", w));
            if (want & OF) line(fmt("of = (((a ^ r) & (b ^ r)) >> %u) & 1;", w - 1));
            szp(w, want);
            return;
        }
        case ZYDIS_MNEMONIC_BSWAP:
            line(write(o[0], fmt("__builtin_bswap32(%s)", read(o[0]).c_str())));
            return;
        case ZYDIS_MNEMONIC_BSF:
        case ZYDIS_MNEMONIC_BSR:
            // A zero source sets ZF and leaves the destination unchanged.
            line(fmt("%s v = %s;", T, read(o[1]).c_str()));
            line(fmt("if (v) { %s }", write(o[0], m == ZYDIS_MNEMONIC_BSF
                                                     ? "(uint32_t)__builtin_ctz(v)"
                                                     : fmt("%uu - (uint32_t)__builtin_clz((uint32_t)v)",
                                                           31).c_str()).c_str()));
            if (want & ZF) line("zf = v == 0;");
            if (want & (CF | OF | SF | PF)) line("cf = of = sf = pf = false;");
            return;
        case ZYDIS_MNEMONIC_RDTSC:
            line("uint64_t t = rdtsc();");
            line("c.eax = (uint32_t)t;");
            line("c.edx = (uint32_t)(t >> 32);");
            return;
        case ZYDIS_MNEMONIC_CPUID:
            line("cpuid(c);");
            return;
        case ZYDIS_MNEMONIC_LAHF:
            line("c.eax = (c.eax & ~0xff00u) | (uint32_t)(sf << 7 | zf << 6 | pf << 2 | 2 | cf) << 8;");
            return;
        case ZYDIS_MNEMONIC_SAHF:
            line("{ const uint32_t h = c.eax >> 8; cf = h & 1; pf = h >> 2 & 1; zf = h >> 6 & 1; sf = h >> 7 & 1; }");
            return;
        case ZYDIS_MNEMONIC_PUSHFD:
            line("uint32_t v = (c.eflags & ~0xcd5u) | cf | pf << 2 | zf << 6 | sf << 7 | (uint32_t)c.df << 10 | of << 11;");
            line("c.esp -= 4;");
            line("wr32(M, c.esp, v);");
            return;
        case ZYDIS_MNEMONIC_POPFD:
            line("uint32_t v = rd32(M, c.esp);");
            line("c.esp += 4;");
            line("cf = v & 1; pf = v >> 2 & 1; zf = v >> 6 & 1; sf = v >> 7 & 1; of = v >> 11 & 1;");
            line("c.df = v >> 10 & 1;");
            line("c.eflags = (v & ~0xcd5u) | 2u;");
            return;
        case ZYDIS_MNEMONIC_PUSHAD:
            line("uint32_t sp = c.esp;");
            line("const uint32_t r[8] = {c.eax, c.ecx, c.edx, c.ebx, sp, c.ebp, c.esi, c.edi};");
            line("for (uint32_t v : r) { c.esp -= 4; wr32(M, c.esp, v); }");
            return;
        case ZYDIS_MNEMONIC_POPAD:
            line("c.edi = rd32(M, c.esp); c.esi = rd32(M, c.esp + 4); c.ebp = rd32(M, c.esp + 8);");
            line("c.ebx = rd32(M, c.esp + 16); c.edx = rd32(M, c.esp + 20); c.ecx = rd32(M, c.esp + 24);");
            line("c.eax = rd32(M, c.esp + 28); c.esp += 32;");
            return;
        case ZYDIS_MNEMONIC_CLC: line("cf = false;"); return;
        case ZYDIS_MNEMONIC_STC: line("cf = true;"); return;
        case ZYDIS_MNEMONIC_CMC: line("cf = !cf;"); return;
        case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0:
        case ZYDIS_MNEMONIC_PREFETCHT1: case ZYDIS_MNEMONIC_PREFETCHT2:
        case ZYDIS_MNEMONIC_LFENCE: case ZYDIS_MNEMONIC_SFENCE: case ZYDIS_MNEMONIC_PAUSE:
            return;
        case ZYDIS_MNEMONIC_MFENCE:
            line("__atomic_thread_fence(__ATOMIC_SEQ_CST);");
            return;
        case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR:
        case ZYDIS_MNEMONIC_BTC: {
            // A register bit offset into memory addresses a bit string.
            const bool reg_offset = o[1].type == ZYDIS_OPERAND_TYPE_REGISTER;
            line(fmt("uint32_t n = %s;", read(o[1], w).c_str()));
            std::string dst;
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && reg_offset) {
                line(fmt("uint32_t a = %s + (uint32_t)((int32_t)n >> %u) * %uu;", ea(o[0]).c_str(),
                         w == 16 ? 4 : 5, w / 8));
                line(fmt("%s v = rd%u(M, a);", T, w));
            } else {
                line(fmt("%s v = %s;", T, read(o[0]).c_str()));
            }
            line(fmt("n &= %uu;", w - 1));
            line("cf = (v >> n) & 1;");
            if (want & ~CF & ALL) line("of = sf = pf = zf = false;");
            if (m != ZYDIS_MNEMONIC_BT) {
                const char* op = m == ZYDIS_MNEMONIC_BTS ? "v | (%s)(1u << n)" : m == ZYDIS_MNEMONIC_BTR
                                     ? "v & (%s)~(1u << n)" : "v ^ (%s)(1u << n)";
                const std::string nv = fmt(op, T);
                if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && reg_offset)
                    line(fmt("wr%u(M, a, (%s)(%s));", w, T, nv.c_str()));
                else
                    line(write(o[0], fmt("(%s)(%s)", T, nv.c_str())));
            }
            return;
        }
        case ZYDIS_MNEMONIC_CMPXCHG: {
            const char* A = w == 8 ? "(uint8_t)c.eax" : w == 16 ? "(uint16_t)c.eax" : "c.eax";
            line(fmt("%s a = %s, b;", T, A));
            if (i.in.attributes & ZYDIS_ATTRIB_HAS_LOCK) {
                if (o[0].type != ZYDIS_OPERAND_TYPE_MEMORY) die("locked form at %08x", i.addr);
                line(fmt("b = atomic_cas<%s>(M, %s, a, %s);", T, ea(o[0]).c_str(), read(o[1]).c_str()));
            } else {
                line(fmt("b = %s;", read(o[0]).c_str()));
                line(fmt("if (a == b) { %s }", write(o[0], read(o[1])).c_str()));
            }
            // Flags as `cmp eax, dest`; eax gets the old value when they differ.
            line(fmt("%s r = (%s)(a - b);", T, T));
            ZydisDecodedOperand acc{};
            acc.type = ZYDIS_OPERAND_TYPE_REGISTER;
            acc.size = (ZyanU16)w;
            acc.reg.value = w == 8 ? ZYDIS_REGISTER_AL : w == 16 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_EAX;
            line(fmt("if (a != b) { %s }", write(acc, "b").c_str()));
            if (want & CF) line("cf = a < b;");
            if (want & OF) line(fmt("of = (((a ^ b) & (a ^ r)) >> %u) & 1;", w - 1));
            szp(w, want);
            return;
        }
        case ZYDIS_MNEMONIC_RCL:
        case ZYDIS_MNEMONIC_RCR: {
            // Rotate through carry, one bit at a time (rare: 64-bit shifts in the CRT).
            const bool left = m == ZYDIS_MNEMONIC_RCL;
            line(fmt("%s a = %s;", T, read(o[0]).c_str()));
            line(fmt("uint32_t n = ((uint32_t)%s & 31) %% %u;", read(o[1]).c_str(), w + 1));
            line("if (n) {");
            line("    bool c0 = cf;");
            line("    for (uint32_t k = 0; k < n; k++) {");
            if (left) {
                line(fmt("        const bool out = (a >> %u) & 1;", w - 1));
                line(fmt("        a = (%s)((uint32_t)a << 1 | (uint32_t)c0);", T));
            } else {
                line("        const bool out = a & 1;");
                line(fmt("        a = (%s)((uint32_t)a >> 1 | (uint32_t)c0 << %u);", T, w - 1));
            }
            line("        c0 = out;");
            line("    }");
            line("    cf = c0;");
            line("    " + write(o[0], "a"));
            if (want & OF)
                line(left ? fmt("    of = ((a >> %u) & 1) ^ cf;", w - 1)
                          : fmt("    of = ((a >> %u) ^ (a >> %u)) & 1;", w - 1, w - 2));
            line("}");
            return;
        }
        case ZYDIS_MNEMONIC_CLD:
            line("c.df = 0;");
            return;
        case ZYDIS_MNEMONIC_STD:
            line("c.df = 1;");
            return;
        case ZYDIS_MNEMONIC_EMMS:
            line("x87::emms(c.fpu);");
            return;
        case ZYDIS_MNEMONIC_INT3:
            line(fmt("fatal(\"int3 (breakpoint) at %08x\");", i.addr));
            return;
        case ZYDIS_MNEMONIC_HLT:
        case ZYDIS_MNEMONIC_UD2:
            line(fmt("fatal(\"%s at %08x\");", m == ZYDIS_MNEMONIC_HLT ? "hlt" : "ud2", i.addr));
            return;
        default:
            break;
        }
        if (is_cmov(m) && condition(m, &cond)) {
            // The source is read even when the condition is false, as on x86.
            line(fmt("%s v = %s;", T, read(o[1]).c_str()));
            line(fmt("if %s { %s }",
                     cond.expr[0] == '(' ? cond.expr : fmt("(%s)", cond.expr).c_str(),
                     write(o[0], "v").c_str()));
            return;
        }
        if (is_loop(m)) {
            if (i.xfer != Xfer::CondJump) die("loop out of the function at %08x", i.addr);
            if (m == ZYDIS_MNEMONIC_JECXZ) {
                line(fmt("if (c.ecx == 0) goto L_%08x;", i.target));
            } else {
                line("c.ecx--;");
                const char* extra = m == ZYDIS_MNEMONIC_LOOPE ? " && zf" : m == ZYDIS_MNEMONIC_LOOPNE ? " && !zf" : "";
                line(fmt("if (c.ecx != 0%s) goto L_%08x;", extra, i.target));
            }
            return;
        }
        if (condition(m, &cond)) {
            if (i.xfer == Xfer::CondTailCall) {
                const std::string e = cond.expr[0] == '(' ? cond.expr : fmt("(%s)", cond.expr);
                line(fmt("if %s {", e.c_str()));
                if (reads_flags(i.target)) store_flags();
                line(callee(i.target, false));
                line("return;");
                line("}");
            } else if (is_jcc(m)) {
                const std::string e = cond.expr[0] == '(' ? cond.expr : fmt("(%s)", cond.expr);
                line(fmt("if %s goto L_%08x;", e.c_str(), i.target));
            } else {
                line(write(o[0], fmt("%s ? 1 : 0", cond.expr)));
            }
            return;
        }
        die("unsupported instruction at %08x: %s", i.addr, i.text.c_str());
    }

private:
    std::string* out_;
    const Image* image_;
    EmitResult* res_;
    uint8_t want_ = 0;  // flags the current instruction must produce
    const DecodedFunction* fn_;
    const FlagAbi* abi_;
};

bool is_call(Xfer x) {
    return x == Xfer::Call || x == Xfer::CallImport || x == Xfer::CallIndirect;
}

}  // namespace

std::string func_symbol(uint32_t addr) { return fmt("f_%08x", addr); }

std::string import_symbol(const std::string& dyld_name) {
    // Drop the one underscore Mach-O prefixes to C names (so `_exit` and
    // `__exit` stay distinct), keep underscores, fold anything else ('$', '.')
    // to '_'.
    std::string s = "imp_";
    size_t k = dyld_name.size() > 1 && dyld_name[0] == '_' ? 1 : 0;
    for (; k < dyld_name.size(); k++) {
        const char ch = dyld_name[k];
        s += std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' ? ch : '_';
    }
    return s;
}

std::string override_symbol(const std::string& symbol) { return "ov_" + import_symbol(symbol).substr(4); }

std::string demangle(const std::string& name) {
    const char* n = name.c_str();
    if (n[0] == '_') n++;  // Mach-O adds a leading underscore
    int status = 0;
    char* d = abi::__cxa_demangle(n, nullptr, nullptr, &status);
    std::string out = status == 0 && d ? d : n;
    std::free(d);
    return out;
}


// Register caching. The guest registers a function uses live in local variables
// rather than in the Context: guest memory is accessed through a uint8_t
// pointer, which may alias anything, so with registers in the Context the C++
// compiler has to reload them after every guest store. The locals are written
// back to the Context before anything else can see it (a call to another
// function, an indirect call, an import, cpuid, fatal, a return) and read again
// after a call. Works on the finished body: c.eax... become eax..., c.xmm[N]
// becomes xmmN. Returns the declarations to put at the top of the function.
// With `abi` (PE), calls and returns copy only what the RegAbi of the function
// at `self` and of the callee asks for.
std::string cache_registers(std::string& body, const RegAbi* abi, uint32_t self) {
    static const char* kGpr[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    auto replace_all = [](std::string& s, const std::string& from, const std::string& to) {
        for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size()))
            s.replace(p, from.size(), to);
    };
    std::vector<std::pair<std::string, std::string>> used;  // local, Context field
    std::vector<uint32_t> bits;                             // of each in a RegAbi mask
    for (const char* const& r : kGpr) {
        const std::string field = std::string("c.") + r;
        if (body.find(field) == std::string::npos) continue;
        replace_all(body, field, r);
        used.emplace_back(r, field);
        bits.push_back(1u << (&r - kGpr));
    }
    for (int k = 0; k < 8; k++) {
        const std::string field = fmt("c.xmm[%d]", k), local = fmt("xmm%d", k);
        if (body.find(field) == std::string::npos) continue;
        replace_all(body, field, local);
        used.emplace_back(local, field);
        bits.push_back(0x100u << k);
    }
    if (used.empty()) return "";
    std::string out_sync, in_sync, decl;
    for (const auto& [local, field] : used) {
        out_sync += field + " = " + local + "; ";
        in_sync += local + " = " + field + "; ";
        decl += fmt("    auto %s = %s;\n", local.c_str(), field.c_str());
    }
    const RegAbi::Info* me = abi && abi->at(self).known ? &abi->at(self) : nullptr;
    const bool check = me && abi->check, junk_mode = check && abi->check == 1, claims = check && abi->check == 2;
    // Copies of the registers in `regs` to (or from) the Context; when checking,
    // those in `junk` are overwritten instead.
    auto to_context = [&](uint32_t regs, uint32_t junk = 0) {
        std::string s;
        for (size_t k = 0; k < used.size(); k++)
            if (bits[k] & regs & me->written) s += used[k].second + " = " + used[k].first + "; ";
            else if (junk_mode && (bits[k] & junk & me->written))
                s += used[k].second + (bits[k] & 0xff ? " = 0xbad00bad; " : " = sse::from64(0xbad00badbad00badull); ");
        return s;
    };
    auto from_context = [&](uint32_t regs) {
        std::string s;
        for (size_t k = 0; k < used.size(); k++)
            if (bits[k] & regs) s += used[k].first + " = " + used[k].second + "; ";
        return s;
    };
    constexpr uint32_t kScratchRegs = 7, kEsp = 16, kSavedRegs = 0xe8, kXmm = 0xff00;
    auto unchanged = [&](uint32_t regs, const std::string& site) {
        std::string s;
        if (check)
            for (size_t k = 0; k < used.size(); k++)
                if (bits[k] & regs) s += fmt("if (%s != %s) abi_broken(\"%s %s\"); ", used[k].second.c_str(), used[k].first.c_str(),
                                             site.c_str(), used[k].first.c_str());
        return s;
    };
    // A register this function wrote and restored but does not write back.
    auto unsaid = [&](uint32_t stored, const std::string& site) {
        return claims ? unchanged(kSavedRegs & me->keeps & me->written & ~stored, site) : std::string();
    };
    // Rewrite line by line: calls get a sync on both sides, returns and fatal
    // calls one before.
    std::string out;
    out.reserve(body.size() + body.size() / 4);
    size_t pos = 0;
    while (pos < body.size()) {
        size_t end = body.find('\n', pos);
        if (end == std::string::npos) end = body.size();
        const std::string line = body.substr(pos, end - pos);
        pos = end + 1;
        const size_t ind = line.find_first_not_of(' ');
        const std::string code = ind == std::string::npos ? "" : line.substr(ind);
        const std::string pad = ind == std::string::npos ? "" : line.substr(0, ind);
        const bool is_call = (code.rfind("f_", 0) == 0 && code.size() > 6 && code.compare(code.size() - 4, 4, "(c);") == 0) ||
                             (code.rfind("imp_", 0) == 0 && code.compare(code.size() - 4, 4, "(c);") == 0) ||
                             code == "call_indirect(c, t);" || code == "cpuid(c);";
        if (me && is_call) {
            const bool tail = body.compare(pos, body.find('\n', pos) - pos, pad + "return;") == 0;
            const uint32_t back = me->out & me->dirty;  // what our caller reads after us
            const bool direct = code.rfind("f_", 0) == 0;
            const std::string site = fmt("%08x: %s", self, code.c_str());
            if (direct) {
                const uint32_t t = (uint32_t)std::stoul(code.substr(2, 8), nullptr, 16);
                const RegAbi::Info& g = abi->at(t);
                const uint32_t out_regs = g.in | (tail ? back | (junk_mode ? me->keeps : 0) : 0);
                if (tail) out += pad + unsaid(out_regs, site + " tail") + "\n";
                out += pad + to_context(out_regs, 0xffff) + "\n" + line + "\n";
                if (!tail) {
                    uint32_t load = g.changes & ~kEsp;
                    if (g.balanced) {
                        if (check) out += pad + fmt("if (c.esp != esp + %du) abi_broken(\"%s esp\");\n", 4 + g.pops, site.c_str());
                        out += pad + fmt("esp += %d; ", 4 + g.pops);
                    } else {
                        load |= kEsp;
                        out += pad;
                    }
                    out += unchanged(kSavedRegs & ~g.changes & (g.in | ~me->written), site) + from_context(load) + "\n";
                }
            } else if (code == "cpuid(c);") {
                out += pad + to_context(0xf) + "\n" + line + "\n" + pad + from_context(0xf) + "\n";
            } else if (code.rfind("imp_", 0) == 0) {
                out += pad + to_context(0xff | (tail ? back : 0), 0xffff) + "\n" + line + "\n";
                if (!tail) out += pad + unchanged(kSavedRegs, site) + from_context(kScratchRegs | kEsp) + "\n";
            } else {
                out += pad + to_context(tail ? 0xffff : 0xff, 0xffff) + "\n" + line + "\n";
                if (!tail) out += pad + unchanged(kSavedRegs, site) + from_context(kScratchRegs | kEsp | (junk_mode ? kXmm : 0)) + "\n";
            }
            if (tail) out += pad + "return;\n", pos = body.find('\n', pos) + 1;
        } else if (me && code == "return;") {
            out += pad + unsaid(me->out & me->dirty, fmt("%08x: return", self)) + "\n";
            out += pad + to_context((me->out & me->dirty) | (junk_mode ? me->keeps : 0), 0xffff) + "\n" + line + "\n";
        } else if (is_call) {
            out += pad + out_sync + "\n" + line + "\n" + pad + in_sync + "\n";
        } else if (code == "return;") {
            out += pad + out_sync + "\n" + line + "\n";
        } else if (code.rfind("default: ", 0) == 0 && code.find("fatal(") != std::string::npos) {
            out += pad + "default: " + out_sync + code.substr(9) + "\n";  // inside the switch
        } else if (code.rfind("if (", 0) == 0 && code.find(") fatal(") != std::string::npos) {
            // The registers for the report, only when it is made: fatal does not return.
            const size_t f = code.find(") fatal(") + 2;
            out += pad + code.substr(0, f) + "{ " + out_sync + code.substr(f) + " }\n";
        } else if (code.find("fatal(") != std::string::npos) {
            out += pad + out_sync + "\n" + line + "\n";
        } else {
            out += line + "\n";
        }
    }
    body = std::move(out);
    return decl;
}

FlagFacts flag_facts(DecodedFunction& fn, const FlagAbi& abi) {
    FlagFacts facts;
    auto flags_in = [&](uint32_t f) -> uint8_t {
        auto it = abi.in.find(f);
        return it == abi.in.end() ? 0 : it->second;
    };
    const bool returns_flags = abi.out.count(fn.start);
    // Other functions this instruction hands over to for good.
    auto leaves_to = [&](const Insn& i) {
        std::vector<uint32_t> to;
        if (i.xfer == Xfer::TailCall || i.xfer == Xfer::CondTailCall) to.push_back(i.target);
        if (i.falls_through && fn.falls_into.count(i.addr + i.in.length)) to.push_back(i.addr + i.in.length);
        for (uint32_t t : i.cases)
            if (!fn.insns.count(t)) to.push_back(t);
        return to;
    };
    for (auto& [a, i] : fn.insns) {
        i.use = i.def = i.may_def = i.live_out = 0;
        flag_effects(i);
        if (i.xfer == Xfer::Call) i.use |= flags_in(i.target);
    }
    auto live_in = [&](uint32_t s) -> uint8_t {
        auto it = fn.insns.find(s);
        if (it == fn.insns.end()) return 0;
        return it->second.use | (it->second.live_out & ~it->second.def);
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = fn.insns.rbegin(); it != fn.insns.rend(); ++it) {
            Insn& i = it->second;
            uint8_t live = 0;
            if (i.falls_through) live |= live_in(i.addr + i.in.length);
            if (i.xfer == Xfer::Jump || i.xfer == Xfer::CondJump) live |= live_in(i.target);
            for (uint32_t t : i.cases) live |= live_in(t);
            for (uint32_t t : leaves_to(i)) live |= flags_in(t);
            if (returns_flags && i.in.mnemonic == ZYDIS_MNEMONIC_RET) live |= ALL;
            if (live != i.live_out) i.live_out = live, changed = true;
        }
    }
    facts.in = live_in(fn.start);
    for (auto& [a, i] : fn.insns) {
        if (i.xfer == Xfer::Call) {
            facts.transfers.insert(i.target);
            if (i.live_out) facts.out.insert(i.target);
        }
        for (uint32_t t : leaves_to(i)) {
            facts.transfers.insert(t);
            if (returns_flags) facts.out.insert(t);
        }
        i.use = i.def = i.may_def = i.live_out = 0;
    }
    return facts;
}


// ---- registers across calls (PE) ----

namespace {

constexpr uint32_t kGprMask = 0xff, kXmmMask = 0xff00, kAllRegs = 0xffff;
enum : uint32_t { rEAX = 1, rECX = 2, rEDX = 4, rEBX = 8, rESP = 16, rEBP = 32, rESI = 64, rEDI = 128 };
constexpr uint32_t kSaved = rEBX | rEBP | rESI | rEDI;     // callee-saved in every x86 convention
constexpr uint32_t kScratch = rEAX | rECX | rEDX;
const char* const kRegField[16] = {"c.eax", "c.ecx", "c.edx", "c.ebx", "c.esp", "c.ebp", "c.esi", "c.edi",
                                   "c.xmm[0]", "c.xmm[1]", "c.xmm[2]", "c.xmm[3]",
                                   "c.xmm[4]", "c.xmm[5]", "c.xmm[6]", "c.xmm[7]"};

struct RegUse { uint32_t use = 0, def = 0, may = 0; };

// The registers the emitted code of one instruction reads and writes, from its
// text: `c.REG = ...;` as a statement of its own writes, any other mention may
// do both.
RegUse text_registers(const std::string& code) {
    RegUse u;
    const bool cond = code.find("if ") != std::string::npos || code.find("while ") != std::string::npos ||
                      code.find("for ") != std::string::npos || code.find("switch ") != std::string::npos;
    auto mentions = [](const std::string& s, size_t from) {
        uint32_t m = 0;
        for (size_t p = s.find("c.", from); p != std::string::npos; p = s.find("c.", p + 2)) {
            if (p && (std::isalnum((unsigned char)s[p - 1]) || s[p - 1] == '_')) continue;
            for (int r = 0; r < 16; r++)
                if (s.compare(p, std::strlen(kRegField[r]), kRegField[r]) == 0) m |= 1u << r;
        }
        return m;
    };
    size_t pos = 0;
    while (pos < code.size()) {
        size_t end = code.find('\n', pos);
        if (end == std::string::npos) end = code.size();
        const size_t b = code.find_first_not_of(' ', pos);
        if (b != std::string::npos && b < end) {
            const std::string l = code.substr(b, end - b);
            int w = -1;
            for (int r = 0; r < 16; r++) {
                const size_t n = std::strlen(kRegField[r]);
                if (l.compare(0, n, kRegField[r]) == 0 && l.compare(n, 3, " = ") == 0) w = r;
            }
            if (w >= 0 && l.find(';') == l.size() - 1) {
                u.use |= mentions(l, std::strlen(kRegField[w])) & ~u.def;
                if (cond) u.may |= 1u << w;
                else u.def |= 1u << w;
            } else if (const uint32_t m = mentions(l, 0)) {
                u.use |= m & ~u.def;
                // Only an assignment, an increment or sse::set* on it writes.
                for (int r = 0; r < 16; r++) {
                    if (!(m >> r & 1)) continue;
                    const std::string f = kRegField[r];
                    bool wr = false;
                    for (size_t p = l.find(f); p != std::string::npos; p = l.find(f, p + 1)) {
                        const size_t q = p + f.size();
                        if (l.compare(q, 3, " = ") == 0 || l.compare(q, 2, "++") == 0 || l.compare(q, 2, "--") == 0 ||
                            l.compare(q, 4, " += ") == 0 || l.compare(q, 4, " -= ") == 0)
                            wr = true;
                        const size_t s = l.rfind("sse::set", p);
                        if (s != std::string::npos && l.find('(', s) + 1 == p) wr = true;
                    }
                    if (wr) u.may |= 1u << r;
                }
            }
        }
        pos = end + 1;
    }
    u.may &= ~u.def;
    return u;
}

struct RegNode {
    enum Kind : uint8_t { Plain, Call, Import, Indirect, Ret, Tail, TailIndirect };
    RegUse r;
    Kind kind = Plain;
    int32_t fall = -1, jump = -1;
    uint32_t target = 0;               // Call, Tail (CondTailCall also falls through)
    std::vector<int32_t> cases;
    std::vector<uint32_t> leaves;      // functions it runs into or its table names
};
struct RegFunc {
    std::vector<RegNode> nodes;        // in address order
    int32_t entry = 0;
    uint32_t written = 0;
    uint32_t direct = 0;  // written in the Context itself (cpuid)
    bool known = false;
};

// Whether a function gives the callee-saved registers back unchanged and
// returns with the stack as the convention says, by following pushes, pops and
// the frame pointer.
struct StackState {
    // From the bottom: a saved register (its mask), or a run of other words;
    // Unknown stands for a call that popped an unknown number of words.
    enum : int { Unknown = -1 };
    struct Item { int tag; int n; bool operator==(const Item&) const = default; };
    std::vector<Item> st, frame;
    bool framed = false, lost = false;
    uint32_t same = kSaved;  // registers that hold the caller's value
    bool operator==(const StackState&) const = default;

    void push(int tag, int n = 1) {
        if (!tag && !st.empty() && !st.back().tag) st.back().n += n;
        else st.push_back({tag, n});
    }
    int pop() {  // the tag of the word on top, 0 for another; -2: past the entry
        if (st.empty()) return -2;
        if (st.back().tag == Unknown) {
            size_t k = st.size();
            while (k && st[k - 1].tag <= 0) k--;
            return k ? -3 : 0;  // the caller decides whether it is the saved one
        }
        const int t = st.back().tag;
        if (--st.back().n == 0) st.pop_back();
        return t;
    }
    bool drop(int words) {
        while (words > 0) {
            if (st.empty()) return false;
            if (st.back().tag == Unknown) return true;
            const int k = std::min(words, st.back().n);
            st.back().n -= k, words -= k;
            if (!st.back().n) st.pop_back();
        }
        return true;
    }
    void merge(const StackState& o) {
        same &= o.same;
        if (framed != o.framed || !(frame == o.frame)) framed = false, frame.clear();
        lost |= o.lost;
        if (lost || st == o.st) return;
        std::vector<Item> a, b;
        for (const Item& i : st) if (i.tag > 0) a.push_back(i);
        for (const Item& i : o.st) if (i.tag > 0) b.push_back(i);
        if (!(a == b)) { lost = true; return; }
        st = {{Unknown, 1}};
        for (const Item& i : a) st.push_back(i), st.push_back({Unknown, 1});
    }
};

uint32_t reg_bit(ZydisRegister r) {
    const ZydisRegister f = ZydisRegisterGetLargestEnclosing(kMode, r);
    if (f < ZYDIS_REGISTER_EAX || f > ZYDIS_REGISTER_EDI) return 0;
    return 1u << (f - ZYDIS_REGISTER_EAX);
}

}  // namespace

void RegAbi::analyse(const Image& image, const std::set<uint32_t>& overridden, const FlagAbi& flags) {
    std::map<uint32_t, RegFunc> fs;
    std::map<uint32_t, std::set<uint32_t>> users;
    for (const Function& f : image.functions()) f_[f.addr];  // defaults: everything
    auto info = [&](uint32_t a) -> Info& { return f_[a]; };

    // The stack walk: false when `a` broke a promise it made before.
    auto walk = [&](DecodedFunction& fn, uint32_t a) {
        std::map<uint32_t, std::pair<StackState, int>> seen;
        std::vector<uint32_t> work{fn.start};
        seen[fn.start] = {StackState{}, 0};
        uint32_t saved = kSaved;
        bool balanced = true;
        int pops = -1;
        auto leave = [&](const StackState& s, int n, uint32_t keeps, bool bal) {
            if ((saved & s.same & keeps) != saved && why_[a].empty()) why_[a] = fmt("leave same %02x keeps %02x", s.same, keeps);
            saved &= s.same & keeps;
            bool clean = !s.lost;
            for (const auto& i : s.st) clean &= i.tag == StackState::Unknown || (i.tag == 0 && s.st.back().tag == StackState::Unknown);
            if (!clean || !bal) balanced = false;
            if (pops >= 0 && pops != n) balanced = false;
            pops = n;
        };
        while (!work.empty()) {
            const uint32_t at = work.back();
            work.pop_back();
            auto& [entry, visits] = seen[at];
            if (++visits > 24) why_[a] = fmt("too many visits at %08x", at);
            if (visits > 24) return std::tuple<uint32_t, bool, int>{0, false, 0};
            StackState s = entry;
            const Insn& i = fn.insns.at(at);
            const auto m = i.in.mnemonic;
            const auto* o = i.ops;
            const uint32_t next = at + i.in.length;
            const bool imm1 = i.in.operand_count_visible > 1 && o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
            const bool esp0 = i.in.operand_count_visible > 0 && o[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                              o[0].reg.value == ZYDIS_REGISTER_ESP;
            auto clobber = [&](uint32_t r) {
                if (r & rESP && !s.lost) why_[a] = fmt("esp lost at %08x %s", at, i.text.c_str());
                s.same &= ~r;
                if (r & rEBP) s.framed = false, s.frame.clear();
                if (r & rESP) s.lost = true, s.st.clear();
            };
            auto call = [&](uint32_t t) {
                const Info& g = info(t);
                clobber(kSaved & ~g.keeps);
                if (g.balanced) { if (!s.lost && !s.drop(g.pops / 4)) clobber(rESP); }
                else s.st.push_back({StackState::Unknown, 1});
            };
            bool done = false;
            if (i.xfer == Xfer::Call) call(i.target), done = true;
            else if (i.xfer == Xfer::CallImport || i.xfer == Xfer::CallIndirect)
                s.st.push_back({StackState::Unknown, 1}), done = true;
            else if (i.xfer == Xfer::CallNext) s.push(0), done = true;
            else if (m == ZYDIS_MNEMONIC_RET) {
                leave(s, i.in.operand_count_visible ? (int)o[0].imm.value.u : 0, kSaved, true);
                done = true;
            } else if (i.xfer == Xfer::TailCall) {
                const Info& g = info(i.target);
                leave(s, g.pops, g.keeps, g.balanced), done = true;
            } else if (i.xfer == Xfer::TailImport || i.xfer == Xfer::JumpIndirect) {
                leave(s, 0, kSaved, false), done = true;
            } else if (m == ZYDIS_MNEMONIC_PUSH && i.in.operand_width == 32) {
                const uint32_t r = o[0].type == ZYDIS_OPERAND_TYPE_REGISTER ? reg_bit(o[0].reg.value) : 0;
                if (!s.lost) s.push(r & s.same);
                done = true;
            } else if (m == ZYDIS_MNEMONIC_POP && o[0].size == 32 && !esp0) {
                const uint32_t r = o[0].type == ZYDIS_OPERAND_TYPE_REGISTER ? reg_bit(o[0].reg.value) : 0;
                int t = s.lost ? 0 : s.pop();
                if (t == -2) clobber(rESP), t = 0;
                if (t == -3) {
                    size_t k = s.st.size();
                    while (k && s.st[k - 1].tag <= 0) k--;
                    if ((uint32_t)s.st[k - 1].tag == r) t = (int)r, s.st.resize(k - 1);
                    else t = 0;
                }
                clobber(r);
                if (r && (uint32_t)t == r) s.same |= r;
                done = true;
            } else if ((m == ZYDIS_MNEMONIC_SUB || m == ZYDIS_MNEMONIC_ADD) && esp0 && imm1) {
                const int32_t v = (int32_t)o[1].imm.value.s * (m == ZYDIS_MNEMONIC_SUB ? 1 : -1);
                if (v % 4) clobber(rESP);
                else if (v > 0) { if (!s.lost) s.push(0, v / 4); }
                else if (!s.lost && !s.drop(-v / 4)) clobber(rESP);
                done = true;
            } else if (m == ZYDIS_MNEMONIC_LEA && esp0 && o[1].mem.base == ZYDIS_REGISTER_ESP &&
                       o[1].mem.index == ZYDIS_REGISTER_NONE) {
                const int32_t v = -(int32_t)o[1].mem.disp.value;
                if (v % 4) clobber(rESP);
                else if (v > 0) { if (!s.lost) s.push(0, v / 4); }
                else if (!s.lost && !s.drop(-v / 4)) clobber(rESP);
                done = true;
            } else if (m == ZYDIS_MNEMONIC_AND && esp0) {
                if (!s.lost) s.st.push_back({StackState::Unknown, 1});
                done = true;
            } else if (m == ZYDIS_MNEMONIC_MOV && esp0 && o[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                       o[1].reg.value == ZYDIS_REGISTER_EBP && s.framed) {
                s.st = s.frame, s.lost = false, done = true;
            } else if (m == ZYDIS_MNEMONIC_MOV && o[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                       o[0].reg.value == ZYDIS_REGISTER_EBP && o[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                       o[1].reg.value == ZYDIS_REGISTER_ESP && !s.lost) {
                clobber(rEBP), s.framed = true, s.frame = s.st, done = true;
            } else if (m == ZYDIS_MNEMONIC_LEAVE && s.framed) {
                s.st = s.frame, s.lost = false;
                const int t = s.pop();
                clobber(rEBP);
                if (t == (int)rEBP) s.same |= rEBP;
                if (t == -2) clobber(rESP);
                done = true;
            }
            if (!done)
                for (unsigned k = 0; k < i.in.operand_count; k++)
                    if (o[k].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                        (o[k].actions & (ZYDIS_OPERAND_ACTION_WRITE | ZYDIS_OPERAND_ACTION_CONDWRITE)))
                        clobber(reg_bit(o[k].reg.value));
            auto to = [&](uint32_t t) {
                if (!fn.insns.count(t)) return;
                auto [it, fresh] = seen.try_emplace(t, s, 0);
                if (!fresh) {
                    StackState j = it->second.first;
                    j.merge(s);
                    if (j == it->second.first) return;
                    it->second.first = j;
                }
                work.push_back(t);
            };
            auto leave_to = [&](uint32_t t) {
                const Info& g = info(t);
                leave(s, g.pops, g.keeps, g.balanced);
            };
            if (i.falls_through) {
                if (fn.falls_into.count(next)) leave_to(next);
                else to(next);
            }
            if (i.xfer == Xfer::Jump || i.xfer == Xfer::CondJump) to(i.target);
            if (i.xfer == Xfer::CondTailCall) leave_to(i.target);
            for (uint32_t t : i.cases) {
                if (fn.insns.count(t)) to(t);
                else leave_to(t);
            }
        }
        return std::tuple<uint32_t, bool, int>{saved, balanced && pops >= 0, std::max(pops, 0)};
    };

    std::set<uint32_t> wanted_whole;  // called by functions without an analysis

    // Every function's instructions as register masks, and optimistic promises.
    for (const Function& f : image.functions()) {
        if (overridden.count(f.addr)) continue;
        DecodedFunction fn = decode_image_function(image, f);
        auto unanalysed = [&] {
            for (const auto& [a, i] : fn.insns) {
                if (i.xfer == Xfer::Call || i.xfer == Xfer::TailCall || i.xfer == Xfer::CondTailCall) wanted_whole.insert(i.target);
                for (uint32_t t : i.cases) wanted_whole.insert(t);
                if (i.falls_through && fn.falls_into.count(a + i.in.length)) wanted_whole.insert(a + i.in.length);
            }
        };
        if (!fn.errors.empty() || !fn.insns.count(fn.start)) { unanalysed(); continue; }
        RegFunc rf;
        std::map<uint32_t, int32_t> index;
        for (const auto& [a, i] : fn.insns) index.emplace(a, (int32_t)index.size());
        rf.entry = index.at(fn.start);
        rf.nodes.reserve(fn.insns.size());
        EmitResult res;
        std::string code;
        Emitter em(&code, &image, &res, &fn, &flags);
        bool ok = true;
        for (const auto& [a, i] : fn.insns) {
            RegNode n;
            code.clear();
            try {
                em.insn(i);
            } catch (const EmitError&) {
                ok = false;
                break;
            }
            n.r = text_registers(code);
            const bool zeroes = (i.in.mnemonic == ZYDIS_MNEMONIC_XOR || i.in.mnemonic == ZYDIS_MNEMONIC_SUB ||
                                 i.in.mnemonic == ZYDIS_MNEMONIC_XORPS || i.in.mnemonic == ZYDIS_MNEMONIC_PXOR ||
                                 i.in.mnemonic == ZYDIS_MNEMONIC_XORPD) &&
                                i.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && i.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                i.ops[0].reg.value == i.ops[1].reg.value && i.ops[0].size >= 32;
            if (zeroes) n.r.use = 0;
            const uint32_t next = a + i.in.length;
            auto at = [&](uint32_t t) { auto it = index.find(t); return it == index.end() ? -1 : it->second; };
            if (i.falls_through) {
                n.fall = at(next);
                if (fn.falls_into.count(next)) n.leaves.push_back(next);
            }
            switch (i.xfer) {
            case Xfer::Call: n.kind = RegNode::Call, n.target = i.target; break;
            case Xfer::CallImport: n.kind = RegNode::Import; break;
            case Xfer::CallIndirect: n.kind = RegNode::Indirect; break;
            case Xfer::Ret: n.kind = RegNode::Ret; break;
            case Xfer::TailCall: n.kind = RegNode::Tail, n.leaves.push_back(i.target); break;
            case Xfer::CondTailCall: n.leaves.push_back(i.target); break;
            case Xfer::TailImport: case Xfer::JumpIndirect: n.kind = RegNode::TailIndirect; break;
            case Xfer::Jump: case Xfer::CondJump: n.jump = at(i.target); break;
            case Xfer::JumpTable:
                for (uint32_t t : i.cases) {
                    if (at(t) >= 0) n.cases.push_back(at(t));
                    else n.leaves.push_back(t);
                }
                break;
            default: break;
            }
            // `cpuid(c)` works on the Context.
            if (i.in.mnemonic == ZYDIS_MNEMONIC_CPUID) n.r.use |= rEAX | rECX, n.r.def |= kScratch | rEBX, rf.direct |= kScratch | rEBX;
            rf.written |= n.r.def | n.r.may;
            if (n.kind == RegNode::Call) users[n.target].insert(f.addr);
            for (uint32_t t : n.leaves) users[t].insert(f.addr);
            rf.nodes.push_back(std::move(n));
        }
        if (!ok) { unanalysed(); continue; }
        rf.known = true;
        fs.emplace(f.addr, std::move(rf));
        Info& g = info(f.addr);
        g.keeps = kSaved, g.balanced = true, g.known = true;
        for (const auto& [a, i] : fn.insns)
            if (i.in.mnemonic == ZYDIS_MNEMONIC_RET) {
                g.pops = i.in.operand_count_visible ? (int)i.ops[0].imm.value.u : 0;
                break;
            }
    }

    // Promises that do not hold are withdrawn until the rest agree.
    std::set<uint32_t> todo;
    for (const auto& [a, rf] : fs) todo.insert(a);
    std::map<uint32_t, int> tries;
    while (!todo.empty()) {
        const uint32_t a = *todo.begin();
        todo.erase(todo.begin());
        const Function* f = image.function_at(a);
        DecodedFunction fn = decode_image_function(image, *f);
        const auto [keeps, balanced, pops] = walk(fn, a);
        Info& g = info(a);
        const Info was = g;
        g.keeps &= keeps;
        if (++tries[a] > 8) g.balanced = false;
        else g.balanced = g.balanced && balanced, g.pops = pops;
        if (!g.balanced) g.pops = 0;
        if (g.keeps != was.keeps || g.balanced != was.balanced || g.pops != was.pops)
            for (uint32_t u : users[a])
                if (fs.count(u)) todo.insert(u);
    }

    // What each function may change for its callers.
    for (const auto& [a, rf] : fs) info(a).changes = rf.written & ~info(a).keeps, todo.insert(a);
    while (!todo.empty()) {
        const uint32_t a = *todo.begin();
        todo.erase(todo.begin());
        Info& g = info(a);
        uint32_t m = g.changes;
        for (const RegNode& n : fs.at(a).nodes) {
            if (n.kind == RegNode::Call) m |= info(n.target).changes;
            for (uint32_t t : n.leaves) m |= info(t).changes;
            if (n.kind == RegNode::Indirect || n.kind == RegNode::TailIndirect) m |= kScratch | rESP | kXmmMask;
            if (n.kind == RegNode::Import) m |= kScratch | rESP;
        }
        m &= ~g.keeps;
        if (m != g.changes) {
            g.changes = m;
            for (uint32_t u : users[a])
                if (fs.count(u)) todo.insert(u);
        }
    }

    // What each function reads of the Context, what it leaves changed there,
    // and what its callers read there after it.
    for (auto& [a, rf] : fs) {
        Info& g = info(a);
        g.in = rESP, g.dirty = 0;
        g.out = wanted_whole.count(a) ? 0xffff : rEAX | rEDX | rESP | kSaved;
        g.written = rf.written;
        todo.insert(a);
    }
    std::vector<uint32_t> live;
    while (!todo.empty()) {
        const uint32_t a = *todo.begin();
        todo.erase(todo.begin());
        RegFunc& rf = fs.at(a);
        Info& g = info(a);
        uint32_t dirty = g.dirty | rf.direct | (rf.written & ~g.keeps);
        for (const RegNode& n : rf.nodes) {
            if (n.kind == RegNode::Call) dirty |= info(n.target).dirty | (info(n.target).in & rf.written);
            for (uint32_t t : n.leaves) dirty |= info(t).dirty | (info(t).in & rf.written);
            if (n.kind == RegNode::Indirect || n.kind == RegNode::Import)
                dirty |= kScratch | rESP | (rf.written & kGprMask) | (n.kind == RegNode::Indirect ? kXmmMask : 0);
            if (n.kind == RegNode::TailIndirect) dirty |= kScratch | rESP | kXmmMask | rf.written;
        }
        const size_t count = rf.nodes.size();
        live.assign(count, 0);
        auto out_of = [&](const RegNode& n) {
            uint32_t l = 0;
            if (n.fall >= 0) l |= live[(size_t)n.fall];
            if (n.jump >= 0) l |= live[(size_t)n.jump];
            for (int32_t t : n.cases) l |= live[(size_t)t];
            for (uint32_t t : n.leaves) l |= info(t).in | (g.out & dirty & ~info(t).changes);
            return l;
        };
        auto before = [&](const RegNode& n, uint32_t l) {
            switch (n.kind) {
            case RegNode::Call: l = (l & ~info(n.target).changes) | info(n.target).in; break;
            case RegNode::Import: l = (l & ~kScratch) | kGprMask; break;
            case RegNode::Indirect: l = (l & ~(kScratch | kXmmMask)) | kGprMask; break;
            case RegNode::Ret: l = g.out & dirty; break;
            case RegNode::TailIndirect: l = kGprMask | (g.out & rf.written); break;
            default: break;
            }
            return (l & ~n.r.def) | n.r.use;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t k = count; k-- > 0;) {
                const uint32_t l = before(rf.nodes[k], out_of(rf.nodes[k]));
                if (l != live[k]) live[k] = l, changed = true;
            }
        }
        const uint32_t in = g.in | live[(size_t)rf.entry];
        if (in != g.in || dirty != g.dirty) {
            g.in = in, g.dirty = dirty;
            for (uint32_t u : users[a])
                if (fs.count(u)) todo.insert(u);
        }
        auto wants = [&](uint32_t t, uint32_t regs) {
            Info& h = info(t);
            if ((h.out | regs) == h.out) return;
            h.out |= regs;
            if (fs.count(t)) todo.insert(t);
        };
        for (const RegNode& n : rf.nodes) {
            if (n.kind == RegNode::Call) {
                const Info& h = info(n.target);
                wants(n.target, out_of(n) & (h.changes | (h.dirty & ~rf.written)));
            }
            for (uint32_t t : n.leaves) wants(t, g.out & info(t).dirty);
        }
    }

    if (const char* dbg = std::getenv("SCIMITAR_REGABI_DEBUG")) {
        std::FILE* f = std::fopen(dbg, "w");
        for (const auto& [a, g] : f_)
            std::fprintf(f, "%08x known %d inner %d soft %d keeps %02x bal %d pops %d in %04x changes %04x dirty %04x out %04x written %04x why %s\n", a, g.known,
                         image.inner_start(a), image.soft_start(a), g.keeps, g.balanced, g.pops, g.in, g.changes, g.dirty, g.out, g.written, why_[a].c_str());
        std::fclose(f);
    }
    size_t keeps_all = 0, bal = 0, xmm_in = 0, xmm_out = 0;
    for (const auto& [a, rf] : fs) {
        const Info& g = info(a);
        keeps_all += g.keeps == kSaved, bal += g.balanced, xmm_in += (g.in & kXmmMask) != 0, xmm_out += (g.out & kXmmMask & g.dirty) != 0;
    }
    std::fprintf(stderr, "registers across calls: of %zu functions %zu keep the saved registers, %zu return the stack as expected, "
                         "%zu read vector registers of their caller, %zu return them\n", fs.size(), keeps_all, bal, xmm_in, xmm_out);
}

// ---- one NaN check for a stretch of SSE arithmetic ----
// arm64 computes what x86 does except for the bits of some NaNs (the sign of a
// generated one, which of two operands is passed on), so sse.h checks every
// result. But NaN operands give NaN results: when the last value of a chain is
// a number, so was every value it came from. So in straight-line code without
// writes to memory the operations run unchecked (sse::fast), and the registers
// that may hold a NaN's wrong bits are checked together where those bits could
// be seen: before a store, a bitwise operation, a jump, a call. When one is a
// NaN, the stretch is redone from its starting registers with the exact
// operations. Comparisons and conversions to integers treat all NaNs alike.
class NanRun {
public:
    NanRun(std::string& body, const DecodedFunction& fn, const std::set<uint32_t>& labels)
        : body_(body), fn_(fn), labels_(labels) {}

    // Before `i` is emitted: ends the run unless `i` can be part of it, and
    // starts one with it if there is none.
    void before(const Insn& i) {
        const uint32_t next = i.addr + i.in.length;
        inside_ = false;
        if (!i.falls_through || i.xfer != Xfer::None || !fn_.insns.count(next) || fn_.falls_into.count(next)) return flush(i.addr);
        State s = active_ ? state_ : State{};
        int step = apply(i, s);
        if (step < 0 && active_) flush(i.addr), s = State{}, step = apply(i, s);
        if (step < 0) return;
        if (!active_) active_ = true, start_ = body_.size(), count_ = 0;
        state_ = s, count_ += step, inside_ = true;
    }
    bool inside() const { return inside_; }

    // Ends the run; `next` is the instruction that comes after it.
    void flush(uint32_t next) {
        if (!active_) return;
        active_ = false, inside_ = false;
        const State s = state_;
        if (count_ < 2) return;
        const std::string exact = body_.substr(start_);
        for (const char* w : {"wr8(", "wr16(", "wr32(", "wr64(", "wr80(", "st128(", "c.fpu", "(c)", "(c,", "goto ", "fatal(", "return"})
            if (exact.find(w) != std::string::npos) throw EmitError(fmt("NaN run with %s before %08x", w, next));
        std::string fast = exact;
        static const char* kOps[] = {"addss", "subss", "mulss", "divss", "addsd", "subsd", "mulsd", "divsd", "addps", "subps", "mulps", "divps",
                                     "addpd", "subpd", "mulpd", "divpd", "sqrtss", "sqrtsd", "sqrtps", "sqrtpd", "rcpss", "rcpps", "rsqrtss", "rsqrtps"};
        for (const char* op : kOps) {
            const std::string from = fmt("sse::%s(", op), to = fmt("sse::fast::%s(", op);
            for (size_t p = fast.find(from); p != std::string::npos; p = fast.find(from, p + to.size())) fast.replace(p, from.size(), to);
        }
        std::string ok;
        for (int k = 0; k < 8; k++)
            if (s.lanes[k] && !dead_from(next, k))
                ok += fmt("%ssse::ok_%c<%d>(c.xmm[%d])", ok.empty() ? "" : " & ", s.dbl[k] ? 'd' : 's', s.lanes[k], k);
        body_.resize(start_);
        const RegUse r = text_registers(exact);
        std::string save, back;
        for (int k = 0; k < 8; k++)
            if ((r.def | r.may) >> k & 1) save += fmt("        const uint32_t s%d = %s;\n", k, kRegField[k]), back += fmt("            %s = s%d;\n", kRegField[k], k);
        for (int k = 0; k < 8; k++)
            if ((r.def | r.may) >> (8 + k) & 1)
                save += fmt("        const sse::X v%d = c.xmm[%d];\n", k, k), back += fmt("            c.xmm[%d] = v%d;\n", k, k);
        static const bool check = std::getenv("SCIMITAR_RECOMP_CHECK") && std::atoi(std::getenv("SCIMITAR_RECOMP_CHECK")) == 3;
        if (check) {  // both ways, and compared
            std::string keep, same;
            for (int k = 0; k < 8; k++)
                if ((r.def | r.may) >> k & 1) keep += fmt("            const uint32_t t%d = %s;\n", k, kRegField[k]), same += fmt(" && t%d == %s", k, kRegField[k]);
            for (int k = 0; k < 8; k++)
                if ((r.def | r.may) >> (8 + k) & 1 && !(s.lanes[k] && dead_from(next, k)))
                    keep += fmt("            const sse::X w%d = c.xmm[%d];\n", k, k), same += fmt(" && !std::memcmp(&w%d, &c.xmm[%d], 16)", k, k);
            body_ += "    {\n" + save + fast + "        const bool good = " + (ok.empty() ? "true" : "sse::all_ok(" + ok + ")") + ";\n        {\n" + keep +
                     "            const bool f0 = cf, f1 = pf, f2 = zf, f3 = sf, f4 = of;\n" + back + exact +
                     "            nan_run_checked(" + fmt("0x%08x", next) + ", good, f0 == cf && f1 == pf && f2 == zf && f3 == sf && f4 == of" + same + ");\n        }\n    }\n";
            return;
        }
        if (ok.empty()) {  // nothing that could be a NaN is left: compared or converted
            body_ += fast;
            return;
        }
        body_ += "    {\n" + save + fast + "        if (__builtin_expect(!sse::all_ok(" + ok + "), 0)) {\n" + back + exact + "        }\n    }\n";
    }

private:
    // Per xmm register: the 32-bit lanes that may hold a NaN's wrong bits, and
    // whether they are doubles (then lanes in pairs).
    struct State {
        uint8_t lanes[8] = {};
        bool dbl[8] = {};
    };
    static int xmm_of(const ZydisDecodedOperand& o) { return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_XMM0 && o.reg.value <= ZYDIS_REGISTER_XMM7 ? o.reg.value - ZYDIS_REGISTER_XMM0 : -1; }

    // The effect of `i` on `s`: how many checks it saves (0 or 1), or -1 when
    // it cannot be part of a run in this state.
    static int apply(const Insn& i, State& s) {
        const auto m = i.in.mnemonic;
        const auto* o = i.ops;
        const unsigned n = i.in.operand_count_visible;
        const int d = n > 0 ? xmm_of(o[0]) : -1, r = n > 1 ? xmm_of(o[1]) : -1;
        for (unsigned k = 0; k < n; k++)
            if (o[k].type == ZYDIS_OPERAND_TYPE_REGISTER && o[k].reg.value >= ZYDIS_REGISTER_MM0 && o[k].reg.value <= ZYDIS_REGISTER_MM7) return -1;
        auto lanes = [&](int k) -> uint8_t { return k < 0 ? 0 : s.lanes[k]; };
        auto single = [&](int k) { return k < 0 || !s.lanes[k] || !s.dbl[k]; };  // nothing marked as double
        auto dbl = [&](int k) { return k < 0 || !s.lanes[k] || s.dbl[k]; };
        auto set = [&](uint8_t l, bool is_dbl) { s.lanes[d] = l, s.dbl[d] = is_dbl; };
        const bool reg0 = n > 0 && o[0].type == ZYDIS_OPERAND_TYPE_REGISTER;
        const uint32_t imm = n > 2 && o[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (uint32_t)(o[2].imm.value.u & 0xff) : 0;
        switch (m) {
        // Integer code that writes registers only.
        case ZYDIS_MNEMONIC_MOV: case ZYDIS_MNEMONIC_LEA: case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR: case ZYDIS_MNEMONIC_SHL:
        case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC:
        case ZYDIS_MNEMONIC_IMUL: case ZYDIS_MNEMONIC_MOVZX: case ZYDIS_MNEMONIC_MOVSX: case ZYDIS_MNEMONIC_NEG:
        case ZYDIS_MNEMONIC_NOT:
            return reg0 ? 0 : -1;
        case ZYDIS_MNEMONIC_CMP: case ZYDIS_MNEMONIC_TEST: case ZYDIS_MNEMONIC_CDQ: case ZYDIS_MNEMONIC_NOP: return 0;

        case ZYDIS_MNEMONIC_ADDPS: case ZYDIS_MNEMONIC_SUBPS: case ZYDIS_MNEMONIC_MULPS: case ZYDIS_MNEMONIC_DIVPS:
            if (!single(d) || !single(r)) return -1;
            return set(15, false), 1;
        case ZYDIS_MNEMONIC_SQRTPS: case ZYDIS_MNEMONIC_RCPPS: case ZYDIS_MNEMONIC_RSQRTPS:
            if (!single(r)) return -1;
            return set(15, false), 1;
        case ZYDIS_MNEMONIC_ADDSS: case ZYDIS_MNEMONIC_SUBSS: case ZYDIS_MNEMONIC_MULSS: case ZYDIS_MNEMONIC_DIVSS:
        case ZYDIS_MNEMONIC_SQRTSS: case ZYDIS_MNEMONIC_RCPSS: case ZYDIS_MNEMONIC_RSQRTSS:
            if (!single(d) || !single(r)) return -1;
            return set(lanes(d) | 1, false), 1;
        case ZYDIS_MNEMONIC_ADDPD: case ZYDIS_MNEMONIC_SUBPD: case ZYDIS_MNEMONIC_MULPD: case ZYDIS_MNEMONIC_DIVPD:
            if (!dbl(d) || !dbl(r)) return -1;
            return set(15, true), 1;
        case ZYDIS_MNEMONIC_SQRTPD:
            if (!dbl(r)) return -1;
            return set(15, true), 1;
        case ZYDIS_MNEMONIC_ADDSD: case ZYDIS_MNEMONIC_SUBSD: case ZYDIS_MNEMONIC_MULSD: case ZYDIS_MNEMONIC_DIVSD:
        case ZYDIS_MNEMONIC_SQRTSD:
            if (!dbl(d) || !dbl(r)) return -1;
            return set(lanes(d) | 3, true), 1;
        // One of the operands, chosen by a comparison.
        case ZYDIS_MNEMONIC_MINPS: case ZYDIS_MNEMONIC_MAXPS:
            if (!single(d) || !single(r)) return -1;
            return set(lanes(d) | lanes(r), false), 0;
        case ZYDIS_MNEMONIC_MINSS: case ZYDIS_MNEMONIC_MAXSS:
            if (!single(d) || !single(r)) return -1;
            return set(lanes(d) | (lanes(r) & 1), false), 0;
        case ZYDIS_MNEMONIC_MINPD: case ZYDIS_MNEMONIC_MAXPD:
            if (!dbl(d) || !dbl(r)) return -1;
            return set(lanes(d) | lanes(r), true), 0;
        case ZYDIS_MNEMONIC_MINSD: case ZYDIS_MNEMONIC_MAXSD:
            if (!dbl(d) || !dbl(r)) return -1;
            return set(lanes(d) | (lanes(r) & 3), true), 0;

        case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVUPD:
        case ZYDIS_MNEMONIC_MOVDQA: case ZYDIS_MNEMONIC_MOVDQU:
            if (d < 0) return -1;
            return set(lanes(r), r >= 0 && s.dbl[r]), 0;
        case ZYDIS_MNEMONIC_MOVSS:
            if (d < 0) return -1;
            if (r < 0) return set(0, false), 0;
            if (!single(d) || !single(r)) return -1;
            return set((lanes(d) & 14) | (lanes(r) & 1), false), 0;
        case ZYDIS_MNEMONIC_MOVSD:
            if (d < 0) return -1;  // (also the string instruction)
            if (r < 0) return set(0, false), 0;
            if (lanes(d) && lanes(r) && s.dbl[d] != s.dbl[r]) return -1;
            return set((lanes(d) & 12) | (lanes(r) & 3), lanes(r) ? s.dbl[r] : s.dbl[d]), 0;
        case ZYDIS_MNEMONIC_MOVLPS: case ZYDIS_MNEMONIC_MOVLPD:
            if (d < 0 || r >= 0) return -1;
            return set(lanes(d) & 12, s.dbl[d]), 0;
        case ZYDIS_MNEMONIC_MOVHPS: case ZYDIS_MNEMONIC_MOVHPD:
            if (d < 0 || r >= 0) return -1;
            return set(lanes(d) & 3, s.dbl[d]), 0;
        case ZYDIS_MNEMONIC_MOVHLPS:
            if (d < 0 || r < 0 || (lanes(d) && lanes(r) && s.dbl[d] != s.dbl[r])) return -1;
            return set((lanes(d) & 12) | (lanes(r) >> 2), lanes(r) ? s.dbl[r] : s.dbl[d]), 0;
        case ZYDIS_MNEMONIC_MOVLHPS:
            if (d < 0 || r < 0 || (lanes(d) && lanes(r) && s.dbl[d] != s.dbl[r])) return -1;
            return set((lanes(d) & 3) | (lanes(r) & 3) << 2, lanes(r) ? s.dbl[r] : s.dbl[d]), 0;
        case ZYDIS_MNEMONIC_SHUFPS: {
            if (!single(d) || !single(r)) return -1;
            uint8_t l = 0;
            for (int k = 0; k < 4; k++) l |= ((k < 2 ? lanes(d) : lanes(r)) >> (imm >> (2 * k) & 3) & 1) << k;
            return set(l, false), 0;
        }
        case ZYDIS_MNEMONIC_PSHUFD: {
            if (!single(r)) return -1;
            uint8_t l = 0;
            for (int k = 0; k < 4; k++) l |= (lanes(r) >> (imm >> (2 * k) & 3) & 1) << k;
            return set(l, false), 0;
        }
        case ZYDIS_MNEMONIC_UNPCKLPS: case ZYDIS_MNEMONIC_UNPCKHPS: {
            if (!single(d) || !single(r)) return -1;
            const int h = m == ZYDIS_MNEMONIC_UNPCKHPS ? 2 : 0;
            const uint8_t a = lanes(d) >> h, b = lanes(r) >> h;
            return set((a & 1) | (b & 1) << 1 | (a >> 1 & 1) << 2 | (b >> 1 & 1) << 3, false), 0;
        }

        // Conversions between float sizes pass a NaN on.
        case ZYDIS_MNEMONIC_CVTPS2PD: {
            if (!single(r)) return -1;
            const uint8_t l = lanes(r);
            return set((l & 1 ? 3 : 0) | (l & 2 ? 12 : 0), true), 0;
        }
        case ZYDIS_MNEMONIC_CVTPD2PS: {
            if (!dbl(r)) return -1;
            const uint8_t l = lanes(r);
            return set((l & 3 ? 1 : 0) | (l & 12 ? 2 : 0), false), 0;
        }
        case ZYDIS_MNEMONIC_CVTSS2SD:
            if (!single(r) || (!dbl(d) && (lanes(d) & 12))) return -1;
            return set((lanes(d) & 12) | (lanes(r) & 1 ? 3 : 0), true), 0;
        case ZYDIS_MNEMONIC_CVTSD2SS:
            if (!dbl(r)) return -1;
            if (d == r) {  // lane 1 keeps the upper half of the double
                if (lanes(d) & 12) return -1;
                return set(lanes(d) ? 3 : 0, false), 0;
            }
            if (!single(d)) return -1;
            return set((lanes(d) & 14) | (lanes(r) & 3 ? 1 : 0), false), 0;
        case ZYDIS_MNEMONIC_CVTSI2SS:
            if (!single(d)) return -1;
            return set(lanes(d) & 14, false), 0;
        case ZYDIS_MNEMONIC_CVTSI2SD:
            if (!dbl(d)) return -1;
            return set(lanes(d) & 12, true), 0;

        // To an integer or a comparison: all NaNs are the same.
        case ZYDIS_MNEMONIC_CVTTSS2SI: case ZYDIS_MNEMONIC_CVTSS2SI: return reg0 && single(r) ? 0 : -1;
        case ZYDIS_MNEMONIC_CVTTSD2SI: case ZYDIS_MNEMONIC_CVTSD2SI: return reg0 && dbl(r) ? 0 : -1;
        case ZYDIS_MNEMONIC_UCOMISS: case ZYDIS_MNEMONIC_COMISS: return single(d) && single(r) ? 0 : -1;
        case ZYDIS_MNEMONIC_UCOMISD: case ZYDIS_MNEMONIC_COMISD: return dbl(d) && dbl(r) ? 0 : -1;
        case ZYDIS_MNEMONIC_CMPPS:
            if (!single(d) || !single(r)) return -1;
            return set(0, false), 0;
        case ZYDIS_MNEMONIC_CMPSS:
            if (!single(d) || !single(r)) return -1;
            return set(lanes(d) & 14, false), 0;

        // Bitwise: on values known to be right only.
        case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_PXOR: case ZYDIS_MNEMONIC_XORPD:
            if (d >= 0 && d == r) return set(0, false), 0;
            [[fallthrough]];
        case ZYDIS_MNEMONIC_ANDPS: case ZYDIS_MNEMONIC_ANDNPS: case ZYDIS_MNEMONIC_ORPS: case ZYDIS_MNEMONIC_ANDPD:
        case ZYDIS_MNEMONIC_ANDNPD: case ZYDIS_MNEMONIC_ORPD:
            return d < 0 || lanes(d) || lanes(r) ? -1 : 0;
        default: return -1;
        }
    }

    // Whether the code from `at` on writes xmm`k` whole before it reads it.
    bool dead_from(uint32_t at, int k) const {
        for (int left = 60; left-- > 0;) {
            auto it = fn_.insns.find(at);
            if (it == fn_.insns.end()) return false;
            const Insn& i = it->second;
            if (i.xfer != Xfer::None || !i.falls_through || fn_.falls_into.count(at + i.in.length)) return false;
            const auto* o = i.ops;
            bool named = false;
            for (unsigned q = 0; q < i.in.operand_count; q++) named |= xmm_of(o[q]) == k;
            if (named) {
                if (i.in.operand_count_visible < 2 || xmm_of(o[0]) != k) return false;
                const bool same = xmm_of(o[1]) == k, load = o[1].type == ZYDIS_OPERAND_TYPE_MEMORY;
                switch (i.in.mnemonic) {
                case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVUPD:
                case ZYDIS_MNEMONIC_MOVDQA: case ZYDIS_MNEMONIC_MOVDQU: case ZYDIS_MNEMONIC_CVTPS2PD: case ZYDIS_MNEMONIC_CVTPD2PS:
                case ZYDIS_MNEMONIC_SQRTPS: case ZYDIS_MNEMONIC_PSHUFD:
                    return !same;
                case ZYDIS_MNEMONIC_MOVSS: case ZYDIS_MNEMONIC_MOVSD: return load;
                case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_XORPD: case ZYDIS_MNEMONIC_PXOR: return same;
                default: return false;
                }
            }
            at += i.in.length;
        }
        return false;
    }

    std::string& body_;
    const DecodedFunction& fn_;
    [[maybe_unused]] const std::set<uint32_t>& labels_;
    bool active_ = false, inside_ = false;
    size_t start_ = 0;
    int count_ = 0;
    State state_;
};

EmitResult emit_function(DecodedFunction& fn, const std::string& cname, const Image* image,
                         const std::string& comment, const FlagAbi* abi, const RegAbi* reg_abi) {
    if (!fn.errors.empty()) die("%s: %s", cname.c_str(), fn.errors.front().c_str());
    const bool pe = image && image->is_pe();
    const bool returns_flags = pe && abi && abi->out.count(fn.start);
    // A direct call that hands the flags over, or reads the callee's after it.
    auto passes_in = [&](const Insn& i) { return pe && abi && i.xfer == Xfer::Call && abi->in.count(i.target); };
    auto reads_out = [&](const Insn& i) {
        return pe && abi && i.xfer == Xfer::Call && i.live_out && abi->out.count(i.target);
    };
    // The flags read by the functions this instruction hands over to for good.
    auto em_flags_to = [&](const Insn& i) -> uint8_t {
        if (!abi) return ALL;
        uint8_t f = 0;
        auto add = [&](uint32_t t) {
            auto it = abi->in.find(t);
            if (it != abi->in.end()) f |= it->second;
        };
        if (i.xfer == Xfer::TailCall || i.xfer == Xfer::CondTailCall) add(i.target);
        if (i.falls_through && fn.falls_into.count(i.addr + i.in.length)) add(i.addr + i.in.length);
        for (uint32_t t : i.cases)
            if (!fn.insns.count(t)) add(t);
        return f;
    };
    for (auto& [a, i] : fn.insns) {
        flag_effects(i);
        if (passes_in(i)) i.use = ALL;
    }

    // Backward flag liveness to a fixed point. Flags are dead after ret, tail
    // calls, and calls (callers never read flags a callee left behind), except
    // where the FlagAbi says otherwise.
    auto live_in = [&](uint32_t s) -> uint8_t {
        auto it = fn.insns.find(s);
        if (it == fn.insns.end()) return 0;
        return it->second.use | (it->second.live_out & ~it->second.def);
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = fn.insns.rbegin(); it != fn.insns.rend(); ++it) {
            Insn& i = it->second;
            uint8_t live = 0;
            if (i.falls_through) live |= live_in(i.addr + i.in.length);
            // PE: flags go along to other functions this code transfers to.
            if (pe) live |= em_flags_to(i);
            if (i.xfer == Xfer::Jump || i.xfer == Xfer::CondJump) live |= live_in(i.target);
            for (uint32_t t : i.cases) live |= live_in(t);
            if (returns_flags && i.in.mnemonic == ZYDIS_MNEMONIC_RET) live |= ALL;
            if (live != i.live_out) {
                i.live_out = live;
                changed = true;
            }
        }
    }
    const Insn& entry = fn.insns.at(fn.start);
    const uint8_t live_at_entry = entry.use | (entry.live_out & ~entry.def);

    EmitResult res;
    std::string body;
    Emitter em(&body, image, &res, &fn, pe ? abi : nullptr);
    std::set<uint32_t> jumped_to;
    for (auto& [a, i] : fn.insns)
        if (i.xfer == Xfer::Jump || i.xfer == Xfer::CondJump) jumped_to.insert(i.target);
        else jumped_to.insert(i.cases.begin(), i.cases.end());
    // PE functions may hold code below their entry (reached by jumps back):
    // the body is in address order, so execution starts with a jump.
    if (fn.insns.begin()->first != fn.start) {
        jumped_to.insert(fn.start);
        body += fmt("    goto L_%08x;\n", fn.start);
    }
    NanRun nan(body, fn, jumped_to);
    for (auto& [a, i] : fn.insns) {
        if (jumped_to.count(a)) {
            nan.flush(a);
            em.end_run();
            body += fmt("L_%08x:\n", a);
        }
        if (pe) nan.before(i);
        body += fmt("    // %08x: %s\n    {\n", a, i.text.c_str());
        if (passes_in(i) || (returns_flags && i.in.mnemonic == ZYDIS_MNEMONIC_RET)) em.store_flags();
        em.insn_in_function(i);
        if (reads_out(i)) em.load_flags();
        if (!i.falls_through || !fn.insns.count(a + i.in.length)) em.end_run();
        if (i.falls_through && fn.falls_into.count(a + i.in.length)) {
            // PE: the code runs on into the next function, as if tail-calling it.
            if (em.reads_flags(a + i.in.length)) em.store_flags();
            em.line(func_symbol(a + i.in.length) + "(c);");
            em.line("return;");
            res.callees.insert(a + i.in.length);
        } else if (i.falls_through && !fn.insns.count(a + i.in.length))
            em.line(is_call(i.xfer)
                        ? fmt("fatal(\"returned from a noreturn call at %08x\");", a)
                        : fmt("fatal(\"ran past the end of the function at %08x\");", a));
        body += "    }\n";
        for (uint8_t b = 1; b <= OF; b <<= 1) {
            if (i.def & b && !is_call(i.xfer)) res.flag_writes++;
            if (i.def & b & i.live_out && !is_call(i.xfer)) res.flag_writes_kept++;
        }
    }

    const std::string regs = cache_registers(body, pe ? reg_abi : nullptr, fn.start);

    std::string& out = res.code;
    if (!comment.empty()) out += "// " + comment + "\n";
    // Huge x87 functions (AC1's has 29,000 instructions, 17,000 of them x87)
    // take clang's optimizer more than half an hour: they are left unoptimized.
    size_t x87_insns = 0;
    for (const auto& [a, i] : fn.insns) x87_insns += is_x87(i.in.mnemonic);
    if (x87_insns > 4000) out += "[[clang::optnone]] ";
    out += fmt("void %s(scimitar::Context& c) {\n", cname.c_str());
    out += "    using namespace scimitar;\n    using namespace scimitar::ops;\n";
    out += "    uint8_t* const M = c.mem->base();\n";
    out += "    [[maybe_unused]] bool cf = false, pf = false, zf = false, sf = false, of = false;\n";
    if (live_at_entry && pe)
        out += "    // Flags read before being set: passed in by the code that came here.\n"
               "    cf = c.eflags & 1; pf = c.eflags >> 2 & 1; zf = c.eflags >> 6 & 1; sf = c.eflags >> 7 & 1; "
               "of = c.eflags >> 11 & 1;\n";
    else if (live_at_entry) out += "    // NOTE: flags read before being set; they start as false.\n";
    if (em.used_runs())
        out += "    [[maybe_unused]] x87::V x0, x1, x2, x3, x4, x5, x6, x7;\n    [[maybe_unused]] uint32_t xt;\n";
    out += regs;
    out += body;
    out += "}\n";
    return res;
}

}  // namespace recomp
