// par_275.c - the PhysX 2.7.5.22 core of PhysX System Software 9.09.1112.
//
// Any game on this core gets these hooks. Crazy Machines 2, the title they were checked with, asks for SDK 2.7.5 and must be pinned to this build
// (UnhobbleX_PhysX\v2.7.5): the later 2.7.5.43 core that its Steam installer brings changes its puzzles. The fluid step is
// the 2.7.3 family's: the stage driver, particle copy, packet lookup and the cell-hash CRC are the same code (found by call-graph matching against
// 2.7.3.57, see issue #4), while packet reorder, cell-hash build and the particle collision were reworked.
//
// Profile (Ageia Liquid Lab, solution running): the simulation thread spends about 2/3 of its time in particle collision (0x298900 -> 0x2AAD50 ->
// 0x2AC380 / 0x2AB9D0) and 12% in the bitwise CRC step 0x296990 alone. This file installs the exact helper replacements of par_273.c, whose code is
// byte for byte the 2.7.3.50 form in this core:
//   0x296A90 cell-hash CRC (bitwise step 0x296990), called from 0x296B55 and 0x296BD5 (packet lookup 0x296BB0); both callers use only ax afterwards
//   0x2B4046 CRT floor (control word 0x173F, helper 0x2B603A at +0x13)
// Both give the same result for every input, so the simulation stays bit for bit the same. They follow the panel's switch like the 2.7.3 ones.
// The particle collision (the 2/3) runs on several threads with the same result: par_275_coll.c.
#include <windows.h>
#include "par_ctl.h"

extern void logf_(const char* fmt, ...);
extern void par_275_coll_install(unsigned char* base, const char* dir);
extern void par_fluid_helpers_install(unsigned char* base, unsigned crc, unsigned crcbit, unsigned call1, unsigned call2, unsigned floor_, unsigned ctrlfp, int framed);

void par_275_install(unsigned char* base)
{
    par_fluid_helpers_install(base, 0x296A90, 0x296990, 0x296B55, 0x296BD5, 0x2B4046, 0x2B603A, 0);
    par_275_coll_install(base, g_ctl->dir);                              // particle collision on several threads, same result (par_275_coll.c)
}
