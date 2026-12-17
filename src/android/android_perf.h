/* Android: the game's threads on fast cores, through performance hints or
 * by affinity (android_perf.c). */
#pragma once
#include <stdint.h>

/* Once a game frame, on the game thread: the time it worked (ns). */
void mdr_android_perf_frame(uint64_t work_ns);
