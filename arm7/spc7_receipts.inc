// Included only in a receipt build. The ARM7 owns the second half of
// the page. Each slot follows one scalar message, even for repeated bytes.
#include "snesds_apu_receipts.h"

static volatile SnesDsApuReceipts *ReceiptPage7(void)
{
    return (volatile SnesDsApuReceipts *)(SNESDS_SHARED_ARM7 + SNESDS_RECEIPTS_OFFSET);
}

static volatile SnesDsApuReceipt *Receipt(unsigned ticket)
{
    return &ReceiptPage7()->replies[ticket - 1u];
}

// Once the SPC reads a latch, wait for at most one matching output from
// that latch's lifetime. Repeated polling never touches the shared page.
enum { RECEIPT_READ_BIT = 0x80u };
static uint8_t s_latch_ticket[4];

ARM7_COLD static void TraceQueued(uint32_t message, uint32_t end)
{
    const unsigned ticket = (message >> 10) & SNESDS_RECEIPTS_MAX;
    s_q[(s_qt - 1u) & (PORTQ - 1u)].ticket = ticket;
    volatile SnesDsApuReceipt *r = Receipt(ticket);
    r->ring_end = end;
    r->port_value = message & 0x3ffu;
    r->queued_tick = Clock7();
    r->flags = SNESDS_RECEIPT_QUEUED;
}

ARM7_COLD static void CloseLatch(unsigned port, unsigned why)
{
    const unsigned ticket = s_latch_ticket[port] & SNESDS_RECEIPTS_MAX;
    if (ticket) Receipt(ticket)->flags |= why;
    s_latch_ticket[port] = 0;
}

ARM7_COLD static void ClearReceipts(void)
{
    for (unsigned port = 0; port < 4; ++port) CloseLatch(port, SNESDS_RECEIPT_CLEARED);
    for (uint32_t q = s_qh; q != s_qt; ++q) {
        const unsigned ticket = s_q[q & (PORTQ - 1u)].ticket;
        if (ticket) Receipt(ticket)->flags |= SNESDS_RECEIPT_CLEARED;
    }
}

ARM7_COLD static void TraceApplied(const PortWrite7 *w, uint32_t cycle, unsigned extra)
{
    const unsigned port = w->port & 3u;
    if (s_latch_ticket[port]) CloseLatch(port, SNESDS_RECEIPT_REPLACED);
    if (w->ticket) {
        volatile SnesDsApuReceipt *r = Receipt(w->ticket);
        r->applied_cycle = cycle;
        r->flags |= SNESDS_RECEIPT_APPLIED | extra;
        s_latch_ticket[port] = w->ticket;
    }
}

ARM7_COLD static void TraceRead(unsigned port)
{
    volatile SnesDsApuReceipt *r = Receipt(s_latch_ticket[port]);
    r->read_tick = Clock7();
    r->read_cycle = (uint32_t)s_t;
    r->flags |= SNESDS_RECEIPT_READ;
    s_latch_ticket[port] |= RECEIPT_READ_BIT;
}

ARM7_COLD static void TraceMatch(unsigned port)
{
    volatile SnesDsApuReceipt *r = Receipt(s_latch_ticket[port] & SNESDS_RECEIPTS_MAX);
    unsigned flags = SNESDS_RECEIPT_MATCH;
#if SNESDS_EARLY_ECHO_MASK
    if (s_live_ports && s_port_proof[port]) flags |= SNESDS_RECEIPT_PROVEN;
#endif
    r->match_cycle = (uint32_t)s_t;
    r->flags |= flags;
    s_latch_ticket[port] = 0;
}
