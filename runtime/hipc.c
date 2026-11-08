/* IPC message format: HIPC framing with either a CMIF payload ("SFCI" request / "SFCO" reply
 * headers after 16-byte alignment, preceded on domain sessions by a 16-byte domain header) or TIPC
 * (message type >= 16, command = type - 16, data words straight after the headers, result first in
 * the reply). Switch 1 layout; confirmed on Switch 2 for sm (TIPC), and for lm's control requests
 * (CMIF, header version 1) (BINARY_MAP.md). Buffer descriptors follow the Switch 1 encoding. */
#include <string.h>

#include "rt.h"

#define SFCI 0x49434653u
#define SFCO 0x4f434653u

int ipc_parse(uint32_t *msg, IpcRequest *r, int domain) {
    memset(r, 0, sizeof *r);
    r->msg = msg;
    uint32_t w0 = msg[0], w1 = msg[1];
    r->type = w0 & 0xffff;
    r->num_x = (w0 >> 16) & 15;
    r->num_a = (w0 >> 20) & 15;
    r->num_b = (w0 >> 24) & 15;
    r->num_w = (w0 >> 28) & 15;
    r->num_data_words = w1 & 0x3ff;
    int i = 2;
    if (w1 >> 31) {
        uint32_t sh = msg[i++];
        r->send_pid = sh & 1;
        r->num_copy = (sh >> 1) & 15;
        r->num_move = (sh >> 5) & 15;
        if (r->send_pid) { r->pid = msg[i] | (uint64_t)msg[i + 1] << 32; i += 2; }
        for (int k = 0; k < r->num_copy; k++) r->copy[k] = msg[i++];
        for (int k = 0; k < r->num_move; k++) r->move[k] = msg[i++];
    }
    for (int k = 0; k < r->num_x; k++, i += 2) {
        uint32_t a = msg[i], lo = msg[i + 1];
        r->x[k].addr = lo | (uint64_t)((a >> 12) & 15) << 32 | (uint64_t)((a >> 6) & 7) << 36;
        r->x[k].size = a >> 16;
    }
    IpcBuffer *lists[3] = {r->a, r->b, r->w};
    int counts[3] = {r->num_a, r->num_b, r->num_w};
    for (int l = 0; l < 3; l++)
        for (int k = 0; k < counts[l]; k++, i += 3) {
            uint32_t size_lo = msg[i], addr_lo = msg[i + 1], p = msg[i + 2];
            lists[l][k].addr = addr_lo | (uint64_t)((p >> 28) & 15) << 32 | (uint64_t)((p >> 2) & 7) << 36;
            lists[l][k].size = size_lo | (uint64_t)((p >> 24) & 15) << 32;
        }
    r->data = &msg[i];
    /* Receive-list (C) descriptors follow the raw data: flag 2 is one descriptor, n > 2 is n - 2. */
    unsigned cflag = (w1 >> 10) & 15;
    r->num_c = cflag == 2 ? 1 : cflag > 2 ? (int)cflag - 2 : 0;
    for (int k = 0, j = i + r->num_data_words; k < r->num_c; k++, j += 2) {
        r->cbuf[k].addr = msg[j] | (uint64_t)(msg[j + 1] & 0xffff) << 32;
        r->cbuf[k].size = msg[j + 1] >> 16;
    }
    if (r->type >= 16) {  /* TIPC */
        r->tipc = 1;
        r->cmd = r->type - 16;
        r->args = r->data;
        r->nargs = r->num_data_words;
        return 0;
    }
    if (r->type != 4 && r->type != 5 && r->type != 6 && r->type != 7) return 0;  /* close etc.: no payload */
    uint32_t *h = (uint32_t *)(((uintptr_t)r->data + 15) & ~(uintptr_t)15);
    if (domain && (r->type == 4 || r->type == 6)) {
        /* Domain header: u8 command (1 send, 2 close), u8 input object count, u16 payload size,
         * u32 object id, u32 padding, u32 token. */
        r->domain_cmd = h[0] & 0xff;
        r->object_id = h[1];
        h += 4;
        if (r->domain_cmd == 2) return 0;
    }
    if (h[0] != SFCI) return -1;
    r->cmd = h[2];
    r->args = h + 4;
    r->nargs = r->num_data_words - (int)(h + 4 - r->data);
    return 0;
}

/* Write a reply into the message buffer. Replies to domain messages start with a domain header
 * carrying the count of object ids, which follow the output. */
void ipc_reply(const IpcRequest *r, uint32_t result, const uint32_t *out, int nout, const uint32_t *move, int nmove,
               const uint32_t *copy, int ncopy, int domain, const uint32_t *ids, int nids) {
    uint32_t *m = r->msg;
    memset(m, 0, 0x100);
    int special = nmove || ncopy;
    int i = 2;
    m[0] = r->tipc ? r->type : 0;
    if (special) {
        m[i++] = (uint32_t)ncopy << 1 | (uint32_t)nmove << 5;
        for (int k = 0; k < ncopy; k++) m[i++] = copy[k];
        for (int k = 0; k < nmove; k++) m[i++] = move[k];
    }
    if (r->tipc) {
        m[i++] = result;
        for (int k = 0; k < nout; k++) m[i++] = out[k];
        m[1] = (uint32_t)(1 + nout) | (special ? 1u << 31 : 0);
        return;
    }
    uint32_t *h = (uint32_t *)(((uintptr_t)&m[i] + 15) & ~(uintptr_t)15);
    if (domain) {
        h[0] = (uint32_t)nids;
        h[1] = h[2] = h[3] = 0;
        h += 4;
    }
    h[0] = SFCO;
    h[1] = 0;
    h[2] = result;
    h[3] = 0;
    for (int k = 0; k < nout; k++) h[4 + k] = out[k];
    for (int k = 0; k < nids; k++) h[4 + nout + k] = ids[k];
    /* Data words: alignment padding (up to 4), domain header, SFCO header, output, object ids. */
    m[1] = (uint32_t)(4 + (domain ? 4 : 0) + 4 + nout + nids) | (special ? 1u << 31 : 0);
}
