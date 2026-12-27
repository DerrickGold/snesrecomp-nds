// Exercise the console's deadline offer without a cartridge or audio thread.
// Compile as a host executable with unused sections discarded.
#include "../arm9/sa1/sa1_console.c"
#include <assert.h>

static bool sound_ready = true;
bool apu_canAdvanceThrough(const Apu *apu, const ApuMasterClock *clock, uint64_t end) {
    assert(apu == s_apu && clock == &s_master && end > clock->master);
    return sound_ready;
}

int main(void) {
    s_master.master = s_clock.now = 1024;
    s_options.slice = 1000000;
    s_waits.loop[0].parked = s_waits.loop[1].parked = true;
    s_clock.hd_clocked = true;
    s_transfer = 1106;
    s_compare = 1374;
    s_compare_line = 1;
    s_vtime = 1;
    const uint64_t scan = 2388;
    assert(wait_limit(s_transfer, scan) == scan);
    s_nmitimen = 0x20;
    assert(wait_limit(s_transfer, scan) == s_compare);
    s_vtime = 2;
    assert(wait_limit(s_transfer, scan) == scan);
    s_clock.hd_active = 1;
    assert(wait_limit(s_transfer, scan) == s_transfer);
    s_clock.hd_active = 0;
    s_clock.hd_phase = 1;
    assert(wait_limit(s_transfer, scan) == s_transfer);
    s_clock.hd_phase = 0;
    s_clock.hd_clocked = false;
    assert(wait_limit(s_transfer, scan) == s_transfer);
    s_clock.hd_clocked = true;
    assert(wait_limit(s_transfer, s_transfer + 1361) == s_transfer);
    // A synthetic slice end would move after an ordinary return.
    s_options.slice = 100;
    assert(wait_limit(s_transfer, s_clock.now + s_options.slice) == s_transfer);
    s_options.slice = 1000000;
    sound_ready = false;
    assert(wait_limit(s_transfer, scan) == s_transfer);
    sound_ready = true;
    --s_master.master;
    assert(wait_limit(s_transfer, scan) == s_transfer);
    ++s_master.master;
    s_waits.loop[1].parked = false;
    assert(wait_limit(s_transfer, scan) == s_transfer);
    return 0;
}
