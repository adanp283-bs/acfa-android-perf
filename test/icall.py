"""Exercise the production PPU indirect-call dispatch with a tiny host guest table."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1] / 'src/runtime'
src = (root / 'ppu_runtime.cpp').read_text(encoding='utf-8')
hdr = (root / 'ppu_runtime.h').read_text(encoding='utf-8')


def section(s, first, last):
    pos = s.index(first)
    return s[pos:s.index(last, pos)]


code = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>
#define LOG_I(...) ((void)0)
#define LOG_E(...) ((void)0)
using u32 = uint32_t;
using u64 = uint64_t;
namespace ppu {
struct Ctx { u64 r[32]{},lr{}; u32 cia{}; };
using Fn = void(*)(Ctx&);
u32 r32(u32 addr){ assert(addr==32||addr==36); return addr==32 ? 8 : 42; }
}
namespace acfa {
template<class... A>
std::string strprintf(const char* s, A...){return s;}
}
namespace rt {
namespace hle { using Handler=ppu::Fn; bool g_trace=false; }
struct Config{bool lenient=false;} conf;
Config& cfg(){return conf;}
int scopes=0;
struct CallScope{
    CallScope(const char*,ppu::Ctx&){++scopes;}
    ~CallScope(){--scopes;}
};
std::string thread_desc(){return {};}
void dump_ctx(ppu::Ctx&,std::string&){}
[[noreturn]] void fatal(const std::string& s){throw std::runtime_error(s);}
"""
code += section(hdr, 'constexpr u32 kHleCodeBase', 'void ppu_runtime_init()')
code += section(src, 'u32 g_tab_base', 'std::vector<std::pair<uintptr_t')
code += section(src, 'ppu::Fn find_function(', 'std::string guest_backtrace(')
code += '}\nnamespace ppu {\nusing namespace rt;\n'
code += section(src, '[[gnu::noinline]] static void icall_fallback', 'void syscall(Ctx&')
code += r"""
}
int main(){
    using namespace rt;
    ppu::Ctx ctx;
    ppu::Fn table[]={[](ppu::Ctx& c){++c.r[3];}, nullptr, [](ppu::Ctx&){throw 17;}};
    g_tab=table; g_tab_base=8; g_tab_end=20;
    ppu::icall(ctx,8); assert(ctx.r[3]==1);
    auto check_throw=[&](u32 addr){
        try {ppu::icall(ctx,addr); assert(false);}
        catch(int code){assert(code==17 && scopes==0);}
    };
    check_throw(16);
    HleImport h;
    h.fn=[](ppu::Ctx& c){assert(scopes==1); c.r[3]=5;};
    g_import_slots[0]=&h;
    ppu::icall(ctx,kHleCodeBase); assert(ctx.r[3]==5 && scopes==0);
    h.fn=table[2]; check_throw(kHleCodeBase);
    h.lle_opd=32;
    ppu::icall(ctx,kHleCodeBase); assert(ctx.r[2]==42 && ctx.r[3]==6);
    h.lle_opd=0; h.fn=nullptr;
    for(u32 addr:{0u,4u,7u,9u,12u,20u,0xfffffffcu,kHleCodeBase,kHleCodeBase+1,kHleCodeBase+4,kHleOpdBase}){
        try{ppu::icall(ctx,addr); assert(false);}catch(const std::runtime_error&){}
        assert(ctx.r[3]==6 && scopes==0);
    }
    conf.lenient=true;
    ppu::icall(ctx,kHleCodeBase); assert(ctx.r[3]==0);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'icall'
    subprocess.run([os.getenv('CXX', 'g++'), '-std=c++20', '-O2', '-x', 'c++', '-', '-o', exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS direct calls, HLE, LLE, unwind, holes and boundaries')
