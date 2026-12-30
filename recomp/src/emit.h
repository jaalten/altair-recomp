#pragma once
// C++ code generation for decoded i386 functions.
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "flow.h"

namespace recomp {

class Image;

// Thrown when a function cannot be translated (unsupported instruction etc.).
struct EmitError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct EmitResult {
    std::string code;                  // the function definition
    std::set<uint32_t> callees;        // functions it calls or tail-calls directly
    std::set<std::string> imports;     // external imports it calls (dyld names)
    int flag_writes = 0, flag_writes_kept = 0;
};

std::string func_symbol(uint32_t addr);                  // "f_00182660"
std::string import_symbol(const std::string& dyld_name); // "_read$UNIX2003" -> "imp_read_UNIX2003"
// The hand-written replacement of an overridden function, by its symbol:
// "_MacCreateWindow" -> "ov_MacCreateWindow" (folded as import_symbol does).
std::string override_symbol(const std::string& symbol);
std::string demangle(const std::string& mangled);

// Flags that cross function boundaries (PE). Compiled code never reads flags a
// callee left behind, but the hand-written helpers of MSVC's CRT do: _CIsqrt and
// its relatives test their operand in one function and branch on ZF in the next
// one they call. Only the functions listed here pass flags along.
struct FlagAbi {
    std::map<uint32_t, uint8_t> in;  // reads these flags of its caller before setting them
    std::set<uint32_t> out;          // its flags are read after it returns
};
// What one function needs of the others, given what is known of them so far.
struct FlagFacts {
    uint8_t in = 0;                // flags it reads before setting them
    std::set<uint32_t> out;        // functions that must return their flags to it
    std::set<uint32_t> transfers;  // functions it calls, jumps to or runs into
};
FlagFacts flag_facts(DecodedFunction& fn, const FlagAbi& abi);

// Which registers cross calls (PE), as masks: bit 0-7 eax ecx edx ebx esp ebp esi
// edi, bit 8-15 xmm0-7. Generated functions keep the guest registers in locals;
// around a direct call only those the callee reads go to the Context, and only
// those it changes come back. What a function keeps (the callee-saved ones it
// pushes and pops) and how far it moves the stack is found by following its
// stack; calls through pointers and imports follow the calling convention,
// which passes nothing in vector registers.
class RegAbi {
public:
    struct Info {
        uint32_t in = 0xffff;       // read from the Context, by it or what it calls
        uint32_t changes = 0xffff;  // may differ after it
        uint32_t dirty = 0xffff;    // may be overwritten in the Context on the way
        uint32_t out = 0xffff;      // must be right in the Context when it returns
        uint32_t written = 0xffff;  // assigned by its own code
        uint32_t keeps = 0;         // callee-saved registers it is known to keep
        int pops = 0;               // argument bytes it pops, if `balanced`
        bool balanced = false, known = false;
    };
    void analyse(const Image& image, const std::set<uint32_t>& overridden, const FlagAbi& flags);
    const Info& at(uint32_t f) const {
        static const Info all;
        auto it = f_.find(f);
        return it == f_.end() ? all : it->second;
    }
    // Generated code tests the analysis as it runs: registers it calls unused
    // hold junk, and kept ones are compared after each call.
    int check = 0;  // generate self-checking code: 1 junk in what callees should not read, 2 verify what is not written back

private:
    std::map<uint32_t, Info> f_;
    std::map<uint32_t, std::string> why_;
};

// Translates `fn` into `void cname(scimitar::Context& c)`. `image` resolves calls
// and import stubs; it may be null for self-contained code. Throws EmitError
// for code it cannot translate.
EmitResult emit_function(DecodedFunction& fn, const std::string& cname, const Image* image,
                         const std::string& comment, const FlagAbi* abi = nullptr,
                         const RegAbi* regs = nullptr);

}  // namespace recomp
