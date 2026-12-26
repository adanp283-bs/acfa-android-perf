#pragma once

namespace acfa {
inline void cpu_relax() {
#if defined(__x86_64__)
  __asm__ volatile("pause");
#else
  __asm__ volatile("yield");
#endif
}
}
