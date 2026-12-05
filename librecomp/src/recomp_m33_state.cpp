// Host side of output_mode = "m33": the per-thread state mapped code reads (sp, the thread's
// recomp_context, the f0/f2 return pairs) and, under RECOMP_PROBE, the probe hooks.
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>

#include "recomp.h"
#include "recomp_m33.h"

thread_local recomp_m33_tls recomp_m33_state{};
uint8_t* recomp_m33_rdram = nullptr;

#ifdef RECOMP_PROBE
// Counters are process-wide and reported at exit; dropped save slots are per thread (each guest
// thread owns its stack). A violation is printed once per (kind, address) and counted.
namespace {
    struct ProbeTotals {
        std::mutex lock;
        uint64_t entries = 0, calls = 0, kseg1 = 0, kuseg = 0, past8mb = 0;
        uint64_t slot_reads = 0, depth_errors = 0;
        std::set<std::pair<int, uint32_t>> printed;
        ~ProbeTotals() {
            fprintf(stderr,
                "[m33-probe] entries=%llu calls=%llu kseg1=%llu kuseg=%llu past8mb=%llu "
                "dropped_slot_reads=%llu thunk_depth_errors=%llu\n",
                (unsigned long long)entries, (unsigned long long)calls, (unsigned long long)kseg1,
                (unsigned long long)kuseg, (unsigned long long)past8mb,
                (unsigned long long)slot_reads, (unsigned long long)depth_errors);
        }
    };
    ProbeTotals totals;
    thread_local std::set<uint32_t> dropped_slots;
    thread_local int thunk_depth = 0;
    thread_local uint32_t cur_id = 0;

    void report(int kind, const char* what, uint32_t addr) {
        std::lock_guard<std::mutex> lk(totals.lock);
        if (totals.printed.emplace(kind, addr).second && totals.printed.size() <= 200) {
            fprintf(stderr, "[m33-probe] %s 0x%08X in function 0x%08X\n", what, addr, cur_id);
        }
    }
}

extern "C" void recomp_probe_enter(uint32_t id) {
    cur_id = id;
    std::lock_guard<std::mutex> lk(totals.lock);
    totals.entries++;
}

extern "C" void recomp_probe_call(uint32_t site) {
    (void)site;
    std::lock_guard<std::mutex> lk(totals.lock);
    totals.calls++;
}

extern "C" void recomp_probe_addr(uint32_t id, uint32_t addr) {
    (void)id;
    int kind = 0;
    if (addr >= 0xA0000000u && addr < 0xC0000000u) kind = 1;
    else if (addr < 0x80000000u) kind = 2;
    else if ((addr & 0x1FFFFFFFu) >= 0x00800000u) kind = 3;
    if (kind == 0) return;
    {
        std::lock_guard<std::mutex> lk(totals.lock);
        (kind == 1 ? totals.kseg1 : kind == 2 ? totals.kuseg : totals.past8mb)++;
    }
    report(kind, kind == 1 ? "KSEG1 access" : kind == 2 ? "KUSEG access" : "access past 8 MB", addr);
}

extern "C" void recomp_probe_slot_register(uint32_t addr) {
    dropped_slots.insert(addr & ~3u);
}

extern "C" void recomp_probe_slot_read(uint32_t addr) {
    if (dropped_slots.empty() || dropped_slots.count(addr) == 0) return;
    {
        std::lock_guard<std::mutex> lk(totals.lock);
        totals.slot_reads++;
    }
    report(4, "read of a dropped save slot", addr);
}

extern "C" void recomp_probe_slot_write(uint32_t addr) {
    if (!dropped_slots.empty()) dropped_slots.erase(addr);
}

// A frame's slots lie below its entry sp; deeper frames have already exited.
extern "C" void recomp_probe_frame_exit(uint32_t entry_sp) {
    if (dropped_slots.empty()) return;
    dropped_slots.erase(dropped_slots.begin(), dropped_slots.lower_bound(entry_sp));
}

extern "C" void recomp_probe_thunk_depth(int delta) {
    thunk_depth += delta;
    if (thunk_depth < 0) {
        std::lock_guard<std::mutex> lk(totals.lock);
        totals.depth_errors++;
        thunk_depth = 0;
    }
}
#endif
