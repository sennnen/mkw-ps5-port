/* Small services: parental controls (pctl), add-on content (aoc:u), error context (ectx:aw).
 * Command numbers follow Switch 1 until a request shows otherwise. Policy for a personal offline
 * port: no parental restrictions, no add-on content. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

/* ---- pctl: CreateService / CreateServiceWithoutInitialize(pid) -> IParentalControlService ---- */
static void pctl_service_object(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 1: return;  /* Initialize */
    default: ipc_unimplemented(c, x);
    }
}

void pctl_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: case 1: ipc_return_object(x, "pctl:IParentalControlService", pctl_service_object, 0); return;
    default: ipc_unimplemented(c, x);
    }
}
