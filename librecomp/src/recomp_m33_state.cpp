// Host side of output_mode = "m33": the per-thread state mapped code reads (sp, the thread's
// recomp_context, the f0/f2 return pairs) and, under RECOMP_PROBE, the probe hooks.
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <vector>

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
    // Dropped save slots of this thread's live frames. Every guest load and store is checked
    // against them, so membership is a bit per RDRAM word; `stack` keeps the slots in registration
    // order, deepest frame last, so a frame's exit pops its own slots. Addresses outside the 8 MB
    // window (none in practice) keep an ordered set.
    struct DroppedSlots {
        static constexpr uint32_t kWords = 0x00800000u >> 2;
        uint64_t bits[kWords / 64] = {};
        std::vector<uint32_t> stack;
        std::set<uint32_t> outside;
        static bool in_window(uint32_t a) { return (a & 0x1FFFFFFFu) < 0x00800000u; }
        static uint32_t word(uint32_t a) { return (a & 0x007FFFFFu) >> 2; }
        bool test(uint32_t a) const {
            if (!in_window(a)) return outside.count(a) != 0;
            uint32_t w = word(a);
            return bits[w >> 6] >> (w & 63) & 1;
        }
        void set(uint32_t a) {
            if (!in_window(a)) { outside.insert(a); return; }
            uint32_t w = word(a);
            bits[w >> 6] |= 1ull << (w & 63);
            stack.push_back(a);
        }
        void clear(uint32_t a) {
            if (!in_window(a)) { outside.erase(a); return; }
            uint32_t w = word(a);
            bits[w >> 6] &= ~(1ull << (w & 63));
        }
        bool empty() const { return stack.empty() && outside.empty(); }
        // Remove every slot below entry_sp: the exiting frame's (and any deeper, already exited).
        void exit_below(uint32_t entry_sp) {
            while (!stack.empty() && stack.back() < entry_sp) { clear(stack.back()); stack.pop_back(); }
            if (!outside.empty()) outside.erase(outside.begin(), outside.lower_bound(entry_sp));
        }
    };
    thread_local DroppedSlots* dropped_slots_p = nullptr;
    DroppedSlots& dropped() {
        if (!dropped_slots_p) dropped_slots_p = new DroppedSlots();
        return *dropped_slots_p;
    }
#ifdef RECOMP_PROBE_SLOTCHECK
    // The ordered set the bitmap replaced, kept in step and compared on every read.
    thread_local std::set<uint32_t> dropped_ref;
#endif
    thread_local int thunk_depth = 0;
    thread_local uint32_t cur_id = 0;

#ifdef RECOMP_PROBE_COUNT
    // Step 2 measurement: lock-free per-thread hook counts, printed every 2^26 hook calls (the run
    // exits without destructors) with the dropped-slot set's size.
    enum { H_ENTER, H_CALL, H_ADDR, H_SREG, H_SREAD, H_SWRITE, H_FEXIT, H_DEPTH, H_N };
    thread_local uint64_t hook_n[H_N];
    thread_local uint64_t hook_total = 0;
    inline void count(int h) {
        hook_n[h]++;
        if ((++hook_total & ((1ull << 26) - 1)) == 0) {
            fprintf(stderr, "[m33-count] tid=%p total=%llu enter=%llu call=%llu addr=%llu slot_reg=%llu "
                    "slot_read=%llu slot_write=%llu frame_exit=%llu depth=%llu slots_now=%zu cur=0x%08X\n",
                    (void*)&hook_total, (unsigned long long)hook_total,
                    (unsigned long long)hook_n[H_ENTER], (unsigned long long)hook_n[H_CALL],
                    (unsigned long long)hook_n[H_ADDR], (unsigned long long)hook_n[H_SREG],
                    (unsigned long long)hook_n[H_SREAD], (unsigned long long)hook_n[H_SWRITE],
                    (unsigned long long)hook_n[H_FEXIT], (unsigned long long)hook_n[H_DEPTH],
                    dropped().stack.size(), cur_id);
        }
    }
#define COUNT(h) count(h)
#else
#define COUNT(h) ((void)0)
#endif

    void report(int kind, const char* what, uint32_t addr) {
        std::lock_guard<std::mutex> lk(totals.lock);
        if (totals.printed.emplace(kind, addr).second && totals.printed.size() <= 200) {
            fprintf(stderr, "[m33-probe] %s 0x%08X in function 0x%08X\n", what, addr, cur_id);
        }
    }
}

extern "C" void recomp_probe_enter(uint32_t id) {
    COUNT(H_ENTER);
    cur_id = id;
    std::lock_guard<std::mutex> lk(totals.lock);
    totals.entries++;
}

extern "C" void recomp_probe_call(uint32_t site) {
    COUNT(H_CALL);
    (void)site;
    std::lock_guard<std::mutex> lk(totals.lock);
    totals.calls++;
}

extern "C" void recomp_probe_addr(uint32_t id, uint32_t addr) {
    COUNT(H_ADDR);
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
    COUNT(H_SREG);
    if (!dropped().test(addr & ~3u)) dropped().set(addr & ~3u);
#ifdef RECOMP_PROBE_SLOTCHECK
    dropped_ref.insert(addr & ~3u);
#endif
}

extern "C" void recomp_probe_slot_read(uint32_t addr) {
    COUNT(H_SREAD);
    bool hit = dropped().test(addr);
#ifdef RECOMP_PROBE_SLOTCHECK
    if (hit != (dropped_ref.count(addr) != 0)) {
        fprintf(stderr, "[m33-probe] SLOTCHECK mismatch at 0x%08X: bitmap %d set %d\n", addr, hit, !hit);
        abort();
    }
#endif
    if (!hit) return;
    {
        std::lock_guard<std::mutex> lk(totals.lock);
        totals.slot_reads++;
    }
    report(4, "read of a dropped save slot", addr);
}

extern "C" void recomp_probe_slot_write(uint32_t addr) {
    COUNT(H_SWRITE);
    dropped().clear(addr);
#ifdef RECOMP_PROBE_SLOTCHECK
    dropped_ref.erase(addr);
#endif
}

// A frame's slots lie below its entry sp; deeper frames have already exited.
extern "C" void recomp_probe_frame_exit(uint32_t entry_sp) {
    COUNT(H_FEXIT);
    dropped().exit_below(entry_sp);
#ifdef RECOMP_PROBE_SLOTCHECK
    dropped_ref.erase(dropped_ref.begin(), dropped_ref.lower_bound(entry_sp));
#endif
}

extern "C" void recomp_probe_thunk_depth(int delta) {
    COUNT(H_DEPTH);
    thunk_depth += delta;
    if (thunk_depth < 0) {
        std::lock_guard<std::mutex> lk(totals.lock);
        totals.depth_errors++;
        thunk_depth = 0;
    }
}
#endif
