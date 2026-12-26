"""Run test/vmx.cpp on x86 against the normal and modeled AArch64 code paths.

The second pass extracts the actual three AArch64 implementations, substituting
scalar models for the NEON intrinsics. Native ARM tests use vmx.cpp directly.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = (root / "src/ppu/ppu_recomp.h").read_text(encoding="utf8")
test = (root / "test/vmx.cpp").read_text(encoding="utf8")
model = r"""
namespace model {
using ppu::v128;
using ppu::vrev_mask;
using ppu::mk;
struct Vec { u8 x[16]; };
struct uint8x16x2_t { Vec val[2]; };
inline Vec vreinterpretq_u8_m128i(__m128i a) {
  Vec v;
  std::memcpy(&v,&a,16);
  return v;
}
inline __m128i vreinterpretq_m128i_u8(Vec v) {
  __m128i a;
  std::memcpy(&a,&v,16);
  return a;
}
inline Vec vdupq_n_u8(u8 n) {
  Vec v;
  std::memset(&v,n,16);
  return v;
}
inline Vec vaddq_u8(Vec a,Vec b) {
  for(int i=0;i<16;++i)a.x[i]+=b.x[i];
  return a;
}
inline Vec vbicq_u8(Vec a,Vec b) {
  for(int i=0;i<16;++i)a.x[i]&=~b.x[i];
  return a;
}
inline Vec vqtbl1q_u8(Vec table,Vec sel) {
  for(u8& i:sel.x)i=i<16?table.x[i]:0;
  return sel;
}
inline Vec vqtbl2q_u8(uint8x16x2_t table,Vec sel) {
  for(u8& i:sel.x)i=i<32?table.val[i/16].x[i%16]:0;
  return sel;
}
"""
for function in ("lvsl", "lvsr", "vperm"):
    start = header.index("inline v128 " + function + "(")
    end = header.index("\n}", start) + 2
    body = header[start:end].replace("#if defined(__aarch64__)", "#if 1")
    model += body + "\n"
model += "}\n"
for fn in ("lvsl", "lvsr", "vperm"):
    model += "#define " + fn + " model::" + fn + "\n"

with tempfile.TemporaryDirectory(prefix="acfa-vmx-") as d:
    exe = Path(d) / "vmx"
    for name, code in (("x86", test), ("NEON model", test.replace(
            "using namespace ppu;", model + "using namespace ppu;"))):
        print(name, flush=True)
        subprocess.run([os.getenv("CXX", "g++"), "-x", "c++", "-std=c++20", "-O2",
                        "-I" + str(root / "src"), "-msse4.2", "-mavx2", "-mfma",
                        "-o", str(exe), "-"], input=code, text=True, check=True)
        subprocess.run([str(exe)], check=True)
