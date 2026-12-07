#include <new>
#include <cstdio>
#include <cstdlib>
#include <cstdio>
#include <thread>
#include <cassert>
#include <string>

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#if !defined(N64_RECOMP_BAREMETAL)
#include "blockingconcurrentqueue.h"
#endif

#include "ultramodern/threads.hpp"

// Native APIs only used to set thread names for easier debugging
#ifdef _WIN32
#include <Windows.h>
#endif

#include <cstddef>
#include <unordered_map>
#include <mutex>
static std::mutex ctx_shadow_mutex;
static std::unordered_map<int32_t, UltraThreadContext*> ctx_shadow;

static UltraThreadContext* get_thread_context(RDRAM_ARG PTR(OSThread) t_) {
    OSThread* t = TO_PTR(OSThread, t_);
    uintptr_t ctx_val = reinterpret_cast<uintptr_t>(t->context);
    if (ctx_val >= 0x100000000ULL && ctx_val < 0x800000000000ULL)
        return t->context;
    std::lock_guard<std::mutex> lock(ctx_shadow_mutex);
    auto it = ctx_shadow.find(t_);
    if (it != ctx_shadow.end()) {
        t->context = it->second;
        return it->second;
    }
    return nullptr;
}

// A dead thread's shadow entry must go with it, or get_thread_context restores a freed context.
static void forget_thread_context(PTR(OSThread) t_, UltraThreadContext* ctx) {
    std::lock_guard<std::mutex> lock(ctx_shadow_mutex);
    auto it = ctx_shadow.find(t_);
    if (it != ctx_shadow.end() && it->second == ctx) ctx_shadow.erase(it);
}

// Equivalence hashing (MC_FRAME_HASH): the RDRAM offsets of every created guest OSThread's
// `context` field, which holds a host pointer that moves with the binary's layout. Hashes
// compare builds of different code (default vs output_mode = "m33"), so they skip these bytes.
extern "C" size_t ultramodern_host_pointer_spans(uint32_t* offsets, size_t max) {
    std::lock_guard<std::mutex> lock(ctx_shadow_mutex);
    size_t n = 0;
    for (const auto& [t_, ctx] : ctx_shadow) {
        (void)ctx;
        if (n < max) offsets[n] = (uint32_t)t_ - 0x80000000u + (uint32_t)offsetof(OSThread, context);
        n++;
    }
    return n;
}

static ultramodern::threads::callbacks_t threads_callbacks;

void ultramodern::threads::set_callbacks(const callbacks_t& callbacks) {
    threads_callbacks = callbacks;
}

std::string ultramodern::threads::get_game_thread_name(const OSThread* t) {
    if (threads_callbacks.get_game_thread_name == nullptr) {
        return "Game Thread " + std::to_string(t->id);
    }
    return threads_callbacks.get_game_thread_name(t);
}

extern "C" void bootproc();

thread_local bool is_entrypoint_thread = false;
// Whether this thread is part of the game (i.e. the start thread or one spawned by osCreateThread)
thread_local bool is_game_thread = false;
thread_local PTR(OSThread) thread_self = NULLPTR;

void ultramodern::set_entrypoint_thread() {
    ::is_game_thread = true;
    ::is_entrypoint_thread = true;
}

bool ultramodern::is_entrypoint_thread() {
    return ::is_entrypoint_thread;
}

bool ultramodern::is_game_thread() {
    return ::is_game_thread;
}

#if 0
int main(int argc, char** argv) {
    ultramodern::set_entrypoint_thread();

    bootproc();
}
#endif

#if 1
void run_thread_function(uint8_t* rdram, uint64_t addr, uint64_t sp, uint64_t arg);
#else
#define run_thread_function(func, sp, arg) func(arg)
#endif

#if defined(_WIN32)
void ultramodern::set_native_thread_name(const std::string& name) {
    std::wstring wname{name.begin(), name.end()};

    HRESULT r;
    r = SetThreadDescription(
        GetCurrentThread(),
        wname.c_str()
    );
}

void ultramodern::set_native_thread_priority(ThreadPriority pri) {
    int nPriority = THREAD_PRIORITY_NORMAL;

    // Convert ThreadPriority to Win32 priority
    switch (pri) {
        case ThreadPriority::Low:
            nPriority = THREAD_PRIORITY_BELOW_NORMAL;
            break;
        case ThreadPriority::Normal:
            nPriority = THREAD_PRIORITY_NORMAL;
            break;
        case ThreadPriority::High:
            nPriority = THREAD_PRIORITY_ABOVE_NORMAL;
            break;
        case ThreadPriority::VeryHigh:
            nPriority = THREAD_PRIORITY_HIGHEST;
            break;
        case ThreadPriority::Critical:
            nPriority = THREAD_PRIORITY_TIME_CRITICAL;
            break;
        default:
            throw std::runtime_error("Invalid thread priority!");
            break;
    }
    // SetThreadPriority(GetCurrentThread(), nPriority);
}
#elif defined(__linux__)
#include <sys/prctl.h>

void ultramodern::set_native_thread_name(const std::string& name) {
    if (name.length() > 15) {
        // Linux only accepts up to 16 characters including the null terminator for a thread name.
        debug_printf("[Thread] The thread name '%s' will be truncated to 15 characters", name.c_str());
    }

    prctl(PR_SET_NAME, name.c_str());
}

void ultramodern::set_native_thread_priority(ThreadPriority pri) {
    // TODO linux thread priority
    // printf("set_native_thread_priority unimplemented\n");
    // int nPriority = THREAD_PRIORITY_NORMAL;

    // // Convert ThreadPriority to Win32 priority
    // switch (pri) {
    //     case ThreadPriority::Low:
    //         nPriority = THREAD_PRIORITY_BELOW_NORMAL;
    //         break;
    //     case ThreadPriority::Normal:
    //         nPriority = THREAD_PRIORITY_NORMAL;
    //         break;
    //     case ThreadPriority::High:
    //         nPriority = THREAD_PRIORITY_ABOVE_NORMAL;
    //         break;
    //     case ThreadPriority::VeryHigh:
    //         nPriority = THREAD_PRIORITY_HIGHEST;
    //         break;
    //     case ThreadPriority::Critical:
    //         nPriority = THREAD_PRIORITY_TIME_CRITICAL;
    //         break;
    //     default:
    //         throw std::runtime_error("Invalid thread priority!");
    //         break;
    // }
}
#elif defined(__APPLE__)
void ultramodern::set_native_thread_name(const std::string& name) {
    if (name.length() > 15) {
        // Macs seem to only accept up to 16 characters including the null terminator for a thread name.
        debug_printf("[Thread] The thread name '%s' will be truncated to 15 characters", name.c_str());
    }

    pthread_setname_np(name.c_str());
}

void ultramodern::set_native_thread_priority(ThreadPriority pri) {}
#endif

void wait_for_resumed(RDRAM_ARG UltraThreadContext* thread_context) {
    thread_context->running.wait();
    UltraThreadContext* cur = get_thread_context(PASS_RDRAM ultramodern::this_thread());
    if (cur != thread_context) {
        osDestroyThread(PASS_RDRAM NULLPTR);
    }
}

void resume_thread(OSThread* t) {
    uintptr_t ctx_val = reinterpret_cast<uintptr_t>(t->context);
    if (ctx_val < 0x100000000ULL || ctx_val > 0x800000000000ULL) return;
    debug_printf("[Thread] Resuming execution of thread %d\n", t->id);
    t->context->running.signal();
}

void run_next_thread(RDRAM_ARG1) {
    if (ultramodern::thread_queue_empty(PASS_RDRAM ultramodern::running_queue)) {
        throw std::runtime_error("No threads left to run!\n");
    }

    PTR(OSThread) next = ultramodern::thread_queue_pop(PASS_RDRAM ultramodern::running_queue);
    if (next == NULLPTR) return;
    UltraThreadContext* ctx = get_thread_context(PASS_RDRAM next);
    if (!ctx) return;
    debug_printf("[Scheduling] Resuming execution of thread %d\n", TO_PTR(OSThread, next)->id);
    ctx->running.signal();
}

void ultramodern::run_next_thread_and_wait(RDRAM_ARG1) {
    UltraThreadContext* cur_context = get_thread_context(PASS_RDRAM thread_self);
    if (!cur_context) return;
    run_next_thread(PASS_RDRAM1);
    wait_for_resumed(PASS_RDRAM cur_context);
}

void ultramodern::resume_thread_and_wait(RDRAM_ARG OSThread *t) {
    UltraThreadContext* cur_context = get_thread_context(PASS_RDRAM thread_self);
    if (!cur_context) return;
    resume_thread(t);
    wait_for_resumed(PASS_RDRAM cur_context);
}

static void _thread_func(RDRAM_ARG PTR(OSThread) self_, PTR(thread_func_t) entrypoint, PTR(void) arg, UltraThreadContext* thread_context) {
    OSThread *self = TO_PTR(OSThread, self_);
    debug_printf("[Thread] Thread created: %d\n", self->id);
    thread_self = self_;
    is_game_thread = true;

    // Set the thread name
    ultramodern::set_native_thread_name(ultramodern::threads::get_game_thread_name(self));
    ultramodern::set_native_thread_priority(ultramodern::ThreadPriority::High);

    // Signal the initialized semaphore to indicate that this thread can be started.
    thread_context->initialized.signal();

    debug_printf("[Thread] Thread waiting to be started: %d\n", self->id);

    // Wait until the thread is marked as running.
    try {
        wait_for_resumed(PASS_RDRAM thread_context);
    } catch (ultramodern::thread_terminated& terminated) {
    }

    // Make sure the thread wasn't replaced or destroyed before it was started.
    UltraThreadContext* cur_ctx = get_thread_context(PASS_RDRAM self_);
    if (cur_ctx == thread_context) {
        debug_printf("[Thread] Thread started: %d\n", self->id);
        try {
            run_thread_function(PASS_RDRAM entrypoint, self->sp, arg);
        } catch (ultramodern::thread_terminated& terminated) {
        }
    }
    else {
        debug_printf("[Thread] Thread destroyed before being started: %d\n", self->id);
    }

    cur_ctx = get_thread_context(PASS_RDRAM self_);
    if (cur_ctx == thread_context) {
        forget_thread_context(self_, thread_context);
        self->context = nullptr;
        run_next_thread(PASS_RDRAM1);
    }

    // Dispose of this thread now that it's completed or terminated.
    ultramodern::cleanup_thread(thread_context);
}

extern "C" void osStartThread(RDRAM_ARG PTR(OSThread) t_) {
    OSThread* t = TO_PTR(OSThread, t_);
    debug_printf("[os] Start Thread %d\n", t->id);

    // If this is a game thread, insert the new thread into the running queue and then check the running queue.
    if (thread_self) {
        ultramodern::schedule_running_thread(PASS_RDRAM t_);
        ultramodern::check_running_queue(PASS_RDRAM1);
    }
    // Otherwise, immediately start the thread and terminate this one.
    else {
        t->state = OSThreadState::QUEUED;
        resume_thread(t);
        //throw ultramodern::thread_terminated{};
    }
}

// Step mode: thread contexts come from a static pool in creation order, never reused, so the host
// pointer ultramodern keeps in each guest OSThread is the same in every run.
static UltraThreadContext* new_thread_context() {
    if (!ultramodern::deterministic()) return new UltraThreadContext{};
    constexpr int pool_slots = 256;
    alignas(UltraThreadContext) static unsigned char pool[pool_slots][sizeof(UltraThreadContext)];
    static int used = 0;
    if (used == pool_slots) {
        fprintf(stderr, "[det] thread context pool exhausted (%d threads created)\n", pool_slots);
        std::abort();
    }
    return new (pool[used++]) UltraThreadContext{};
}

static void delete_thread_context(UltraThreadContext* context) {
    if (ultramodern::deterministic()) context->~UltraThreadContext();
    else delete context;
}

extern "C" void osCreateThread(RDRAM_ARG PTR(OSThread) t_, OSId id, PTR(thread_func_t) entrypoint, PTR(void) arg, PTR(void) sp, OSPri pri) {
    debug_printf("[os] Create Thread %d\n", id);
    OSThread *t = TO_PTR(OSThread, t_);
    
    t->next = NULLPTR;
    t->queue = NULLPTR;
    t->priority = pri;
    t->id = id;
    t->state = OSThreadState::STOPPED;
    t->sp = sp - 0x10; // Set up the first stack frame

    // Spawn a new thread, which will immediately pause itself and wait until it's been started.
    // Pass the context as an argument to the thread function to ensure that it can't get cleared before the thread captures its value.
    UltraThreadContext* context = new_thread_context();
    t->context = context;
    {
        std::lock_guard<std::mutex> lock(ctx_shadow_mutex);
        ctx_shadow[t_] = context;
    }
    context->host_thread = std::thread{_thread_func, PASS_RDRAM t_, entrypoint, arg, t->context};

    // Wait until the thread is initialized to indicate that it's ready to be started.
    context->initialized.wait();
    debug_printf("[os] Thread %d is ready to be started\n", t->id);
}

extern "C" void osStopThread(RDRAM_ARG PTR(OSThread) t_) {
    if (t_ == NULLPTR) {
        t_ = thread_self;
    }
    // Check if the thread is stopping itself (arg is null or thread_self).
    if (t_ == thread_self) {
        ultramodern::run_next_thread_and_wait(PASS_RDRAM1);
    }
    else {
        assert(false);
    }
}

extern "C" void osDestroyThread(RDRAM_ARG PTR(OSThread) t_) {
    if (t_ == NULLPTR) {
        t_ = thread_self;
    }
    OSThread* t = TO_PTR(OSThread, t_);
    // Check if the thread is destroying itself (arg is null or thread_self)
    if (t_ == thread_self) {
        throw ultramodern::thread_terminated{};
    }
    // Otherwise if the thread isn't stopped, remove it from its currrent queue., 
    if (t->state != OSThreadState::STOPPED) {
        if (t->queue != NULLPTR) {
            ultramodern::thread_queue_remove(PASS_RDRAM t->queue, t_);
        } else {
            ultramodern::host_mq_remove_thread(PASS_RDRAM t_);
        }
    }
    // Check if the thread has already been destroyed to prevent destroying it again.
    UltraThreadContext* cur_context = get_thread_context(PASS_RDRAM t_);
    if (cur_context != nullptr) {
        // Mark the target thread as destroyed and resume it. When it starts it'll check this and terminate itself instead of resuming.
        forget_thread_context(t_, cur_context);
        t->context = nullptr;
        cur_context->running.signal();
    }
}

extern "C" void osSetThreadPri(RDRAM_ARG PTR(OSThread) t_, OSPri pri) {
    if (t_ == NULLPTR) {
        t_ = thread_self;
    }
    OSThread* t = TO_PTR(OSThread, t_);

    if (t->priority != pri) {
        t->priority = pri;

        if (t_ != ultramodern::this_thread() && t->state != OSThreadState::STOPPED) {
            ultramodern::thread_queue_remove(PASS_RDRAM t->queue, t_);
            ultramodern::thread_queue_insert(PASS_RDRAM t->queue, t_);
        }

        ultramodern::check_running_queue(PASS_RDRAM1);
    }
}

extern "C" OSPri osGetThreadPri(RDRAM_ARG PTR(OSThread) t) {
    if (t == NULLPTR) {
        t = thread_self;
    }
    return TO_PTR(OSThread, t)->priority;
}

extern "C" OSId osGetThreadId(RDRAM_ARG PTR(OSThread) t) {
    if (t == NULLPTR) {
        t = thread_self;
    }
    return TO_PTR(OSThread, t)->id;
}

PTR(OSThread) ultramodern::this_thread() {
    return thread_self;
}

static std::thread thread_cleaner_thread;
#if defined(N64_RECOMP_BAREMETAL)
// Baremetal (CPU-die) cleaner queue: the moodycamel lock-free MPMC queue has no
// bare-metal semaphore backend and pulls std::thread::id, none of which the die
// needs -- the cleaner is a single low-rate consumer. This is a GTS-native ring
// with a blocking dequeue (gts_sem), exposing only the two methods threads.cpp
// uses (enqueue / wait_dequeue_timed). Host builds keep the moodycamel queue.
extern "C" {
#include "gts.h"
}
namespace {
class BaremetalCleanerQueue {
    static constexpr int CAP = 16;
    UltraThreadContext* ring_[CAP];
    int head_ = 0, count_ = 0;
    gts_sem_t items_;
public:
    BaremetalCleanerQueue() { gts_sem_init(&items_, 0); }
    void enqueue(UltraThreadContext* x) {
        gts_preempt_disable();
        if (count_ < CAP) { ring_[(head_ + count_) % CAP] = x; count_++; }
        gts_preempt_enable();
        gts_sem_signal(&items_);
    }
    template <class Dur>
    bool wait_dequeue_timed(UltraThreadContext*& out, Dur /*unused on die*/) {
        gts_sem_wait(&items_);                 // block until a thread is queued
        gts_preempt_disable();
        out = ring_[head_]; head_ = (head_ + 1) % CAP; count_--;
        gts_preempt_enable();
        return true;
    }
};
}
static BaremetalCleanerQueue deleted_threads{};
#else
static moodycamel::BlockingConcurrentQueue<UltraThreadContext*> deleted_threads{};
#endif
extern std::atomic_bool exited;

void thread_cleaner_func() {
    using namespace std::chrono_literals;
    while (!exited) {
        UltraThreadContext* to_delete;
        if (deleted_threads.wait_dequeue_timed(to_delete, 10ms)) {
            debug_printf("[Cleanup] Deleting thread context %p\n", to_delete);

            to_delete->host_thread.join();
            delete_thread_context(to_delete);
        }
    }
}

void ultramodern::init_thread_cleanup() {
    thread_cleaner_thread = std::thread{thread_cleaner_func};
}

void ultramodern::cleanup_thread(UltraThreadContext *cur_context) {
    deleted_threads.enqueue(cur_context);
}

void ultramodern::join_thread_cleaner_thread() {
    thread_cleaner_thread.join();
}
