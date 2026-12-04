// ds2-nx (2026-11-18): operation-darkness-nx's src/od_switch_cpu.cpp, without its four-core mode.
//
// opdarkness - mode boost et placement des fils sur la Switch (ds2_switch_cpu.h).

#include "ds2_switch_cpu.h"

#if defined(__SWITCH__)
#include <switch.h>
#endif

namespace ds2::switch_cpu {

#if defined(__SWITCH__)
bool Boost(bool actif) {
  return R_SUCCEEDED(appletSetCpuBoostMode(actif ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal));
}

bool FixerCoeur(int coeur) {
  if (coeur < 0 || coeur > 2) return false;
  return R_SUCCEEDED(svcSetThreadCoreMask(threadGetCurHandle(), coeur, 1u << coeur));
}
// ds2-nx: operation-darkness-nx's four-core mode (core 3) is not in this SDK: no system core.
int CoeurSysteme() { return -1; }
bool VersCoeurSysteme(int) { return false; }
int PrioriteMixage() { return -1; }
#else
bool Boost(bool) { return false; }
bool FixerCoeur(int) { return false; }
int CoeurSysteme() { return -1; }
bool VersCoeurSysteme(int) { return false; }
int PrioriteMixage() { return -1; }
#endif

}  // namespace ds2::switch_cpu
