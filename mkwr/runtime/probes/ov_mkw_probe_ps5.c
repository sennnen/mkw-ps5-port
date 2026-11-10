// The PS5 build leaves out ov_mkw_probe.c (it encodes VP8 test movies, and the console's libvpx is a VP9 decoder only):
// --probe-ov skips that part. Ours (D-054).
#include "host.h"
#include "ov_probe.h"

void probe_mkw_services(void) { rt_log("probe-ov: the MKW services probe needs a VP8 encoder: not on the PS5"); }
