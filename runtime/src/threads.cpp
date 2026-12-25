#include "threads.h"

#include <algorithm>
#include <chrono>
#include <map>

namespace duke {

bool fast_clock = false;
u32 tick_count_at = 0;
extern volatile u32* poll_flag;

// ---- clock ----
using HostClock = std::chrono::steady_clock;
static const HostClock::time_point t0 = HostClock::now();
static std::atomic<u64> skipped{0};  // time not waited for, with fast_clock
u64 now_ns() { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(HostClock::now() - t0).count()) + skipped.load(std::memory_order_relaxed); }
u64 system_time() {
    static const u64 base = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count()) / 100 + 116444736000000000ull;
    return base + now_ns() / 100;
}

// ---- state ----
static std::mutex m;                 // guards the baton and everything other host threads touch
static std::condition_variable idle_cv, end_cv;
static std::vector<Thread*> threads, graves;  // graves: ended, their host threads about to be gone
static Thread* cur = nullptr;
static thread_local Thread* self = nullptr;
static u64 order_counter = 0;
static std::atomic<bool> quit{false}, wake{false};
static bool ended = false;
static u32 next_id = 4;

struct Timer { u32 object; u64 due; u32 period; u32 dpc; };
static std::vector<Timer> timers;
struct Device { std::function<u64(u64)> tick; u64 due = 0; };
static std::vector<Device> devices;
static std::deque<u32> dpcs;
static std::vector<Interrupt> interrupts;
static std::atomic<u32> irq_lines{0};
static bool servicing = false;
static DukeCtx irq_ctx{};
static u32 irq_stack = 0;

Thread* current() { return cur; }
bool stopping() { return quit; }

void poke() {
    wake = true;
    if (poll_flag) *poll_flag = 1;
    std::lock_guard l(m);
    idle_cv.notify_all();
}
void stop() { quit = true; poke(); }
void irq_set(int irq, bool level) {
    const u32 bit = 1u << irq;
    const u32 old = level ? irq_lines.fetch_or(bit) : irq_lines.fetch_and(~bit);
    if (level && !(old & bit)) poke();
}
void add_device(std::function<u64(u64)> tick) { devices.push_back({std::move(tick), 0}); }

u32 irql() { return cur ? rd<u8>(cur->c.fs + 0x24) : 0; }
u32 irql_set(u32 level) {
    const u32 old = irql();
    if (cur) wr<u8>(cur->c.fs + 0x24, u8(level));
    return old;
}

// Parks this host thread for good: the program is ending, or its guest thread has.
[[noreturn]] static void park(std::unique_lock<std::mutex>& l) {
    static std::condition_variable never;
    for (;;) never.wait(l);
}

static Thread* best_ready() {
    Thread* b = nullptr;
    for (Thread* t : threads)
        if (t->state == Thread::Ready && !t->suspended && (!b || t->priority > b->priority || (t->priority == b->priority && t->order < b->order))) b = t;
    return b;
}

// Hands the baton to `t` and waits for it to come back.
static void switch_to(Thread* t) {
    std::unique_lock l(m);
    Thread* me = self;
    if (quit) { ended = true; end_cv.notify_all(); park(l); }
    cur = t;
    t->state = Thread::Running;
    t->ran_at = now_ns();
    if (t == me) return;
    t->go = true;
    t->cv.notify_one();
    if (!me) return;
    if (me->state == Thread::Dead) return;
    me->cv.wait(l, [&] { return me->go; });
    me->go = false;
    if (quit) { ended = true; end_cv.notify_all(); park(l); }
}

// ---- waiting ----
static bool satisfied(Thread* t, bool consume) {
    if (t->objects.empty()) return false;
    auto ready = [&](u32 o) {
        if (rd<u8>(o) == kMutant) return rd<s32>(o + 4) > 0 || r32(o + 0x18) == t->object;
        return rd<s32>(o + 4) > 0;
    };
    auto take = [&](u32 o) {
        switch (rd<u8>(o)) {
        case kEventSync: case kTimerSync: wr<s32>(o + 4, 0); break;
        case kSemaphore: wr<s32>(o + 4, rd<s32>(o + 4) - 1); break;
        case kMutant: wr<s32>(o + 4, rd<s32>(o + 4) - 1); w32(o + 0x18, t->object); break;
        default: break;
        }
    };
    if (t->wait_all) {
        for (u32 o : t->objects) if (!ready(o)) return false;
        if (consume) for (u32 o : t->objects) take(o);
        t->wait_status = 0;
        return true;
    }
    for (size_t i = 0; i < t->objects.size(); i++)
        if (ready(t->objects[i])) {
            if (consume) take(t->objects[i]);
            t->wait_status = u32(i);
            return true;
        }
    return false;
}

static void make_ready(Thread* t) {
    t->state = Thread::Ready;
    t->order = ++order_counter;
    t->objects.clear();
    t->wake_at = ~0ull;
}

static void wake_waiters() {
    for (bool again = true; again;) {
        again = false;
        Thread* best = nullptr;  // the most important waiter gets a synchronization object
        for (Thread* t : threads)
            if (t->state == Thread::Waiting && (!best || t->priority > best->priority) && satisfied(t, false)) best = t;
        if (best) { satisfied(best, true); const u32 s = best->wait_status; make_ready(best); best->wait_status = s; again = true; }
    }
}

void signal(u32 object, s32 state) {
    wr<s32>(object + 4, state);
    if (state > 0) wake_waiters();
}

void reschedule(bool rotate) {
    if (servicing || !cur || cur != self || irql() >= 2) return;
    Thread* b = best_ready();
    if (!b) return;
    if (b->priority > cur->priority || (rotate && b->priority == cur->priority)) {
        cur->state = Thread::Ready;
        if (rotate) cur->order = ++order_counter;
        switch_to(b);
    }
}

static u64 next_due() {
    u64 n = ~0ull;
    for (auto& t : timers) n = std::min(n, t.due);
    for (auto& d : devices) n = std::min(n, d.due);
    for (Thread* t : threads)
        if (t->state == Thread::Waiting) n = std::min(n, t->wake_at);
    return n;
}

// The current thread can't go on: runs others, or waits for something to happen.
static void block() {
    Thread* me = self;
    for (;;) {
        service();
        if (Thread* b = best_ready()) { switch_to(b); return; }
        const u64 due = next_due(), now = now_ns();
        if (due <= now) continue;
        std::unique_lock l(m);
        if (quit) { ended = true; end_cv.notify_all(); park(l); }
        if (wake.exchange(false)) continue;
        if (fast_clock && due != ~0ull) { skipped += due - now; continue; }
        idle_cv.wait_for(l, std::chrono::nanoseconds(std::min<u64>(due - now, 20000000)));
        (void)me;
    }
}

static void deliver_apcs() {
    Thread* t = cur;
    while (!t->apcs.empty()) {
        const Apc a = t->apcs.front();
        t->apcs.pop_front();
        const DukeCtx saved = t->c;
        t->c.r[DUKE_ESP] -= 64;
        guest_call(&t->c, a.routine, {a.context, a.iosb, 0});
        t->c = saved;
    }
}

u32 wait(const std::vector<u32>& objects, bool all, bool alertable, u64 timeout) {
    Thread* t = cur;
    if (alertable && !t->apcs.empty()) { deliver_apcs(); return kStatusUserApc; }
    t->objects = objects;
    t->wait_all = all;
    if (satisfied(t, true)) { t->objects.clear(); return t->wait_status; }
    if (timeout <= now_ns()) {
        t->objects.clear();
        reschedule(true);
        return kStatusTimeout;
    }
    t->alertable = alertable;
    t->wake_at = timeout;
    t->wait_status = kStatusTimeout;
    t->state = Thread::Waiting;
    block();
    t->alertable = false;
    if (t->wait_status == kStatusUserApc) deliver_apcs();
    return t->wait_status;
}

// ---- threads ----
// Not __builtin_setjmp: for Windows, clang 22 stores a frame pointer that is not the one the function uses, so after
// the jump its locals are somewhere else. The null frame tells Windows' longjmp to go straight there, without unwinding.
#ifdef _WIN32
#define SET_WAY_OUT(b) _setjmp(b, nullptr)
#else
#define SET_WAY_OUT(b) _setjmp(b)
#endif
static void thread_main(Thread* t) {
    self = t;
    {
        std::unique_lock l(m);
        t->cv.wait(l, [&] { return t->go; });
        t->go = false;
    }
    // A thread may end from deep inside the game's code; it comes back here so that the host thread ends as usual.
    if (!SET_WAY_OUT(t->way_out)) {
        guest_call(&t->c, t->start, {t->arg1, t->arg2});
        end_thread(t->c.r[DUKE_EAX]);
    }
    t->gone = true;
}
static void bury() {
    std::erase_if(graves, [](Thread* t) {
        if (!t->gone) return false;
        pages_free(t->stack);
        pool_free(t->c.fs);
        delete t;
        return true;
    });
}

Thread* create_thread(u32 start, u32 arg1, u32 arg2, u32 stack_bytes, u32 tls_bytes, bool suspended) {
    bury();
    auto* t = new Thread;
    t->id = next_id += 4;
    t->start = start; t->arg1 = arg1; t->arg2 = arg2;
    t->suspended = suspended;
    t->stack_size = std::max((stack_bytes + 0xFFF) & ~0xFFFu, 0x4000u) + 0x4000;
    t->stack = pages_alloc(t->stack_size, 0, 0, kRam - 1, true);
    if (!t->stack) fatal("The game ran out of memory (thread stack)");
    memset(ptr(t->stack), 0, t->stack_size);
    // Layout the C runtime relies on: the thread-local block ends exactly at StackBase.
    const u32 top = t->stack + t->stack_size - 16, tls = top - tls_bytes;
    t->object = pool_alloc(0x200);
    wr<u8>(t->object, kThreadObject);
    w32(t->object + 0x1C, top);
    w32(t->object + 0x20, t->stack);
    w32(t->object + 0x24, tls);
    w32(t->object + 0x28, tls_bytes ? tls : 0);
    w32(t->object + 0x12C, t->id);
    const u32 pcr = pool_alloc(0x400);
    w32(pcr, 0xFFFFFFFF);           // end of the exception handler chain
    w32(pcr + 4, top);
    w32(pcr + 8, t->stack);
    w32(pcr + 0x18, pcr);
    w32(pcr + 0x1C, pcr);
    w32(pcr + 0x20, pcr + 0x28);    // Prcb
    w32(pcr + 0x28, t->object);     // CurrentThread
    t->c.mem = mem;
    t->c.fs = pcr;
    t->c.fpcw = 0x27F;
    t->c.iflag = 1;
    t->c.mxcsr = 0x1F80;
    t->c.host = t;
    t->c.r[DUKE_ESP] = ((tls_bytes ? tls : top) - 16) & ~15u;
    t->order = ++order_counter;
    threads.push_back(t);
    t->host = std::thread(thread_main, t);
    t->host.detach();
    return t;
}

Thread* thread_of(u32 object) {
    for (Thread* t : threads) if (t->object == object) return t;
    return nullptr;
}

void end_thread(u32 status) {
    Thread* t = cur;
    w32(t->object + 0x120, status);
    signal(t->object, 1);
    t->state = Thread::Dead;
    threads.erase(std::find(threads.begin(), threads.end(), t));
    if (threads.empty()) stop();
    graves.push_back(t);
    block();
    std::longjmp(t->way_out, 1);
}

int resume_thread(Thread* t) {
    const int old = t->suspended;
    if (t->suspended) t->suspended--;
    reschedule();
    return old;
}
int suspend_thread(Thread* t) {
    const int old = t->suspended++;
    if (t == cur) { t->state = Thread::Ready; block(); }
    return old;
}

// ---- timers, deferred calls, interrupts ----
void timer_set(u32 timer, u64 due, u32 period, u32 dpc) {
    timer_cancel(timer);
    wr<s32>(timer + 4, 0);
    wr<u8>(timer + 3, 1);
    timers.push_back({timer, due, period, dpc});
}
bool timer_cancel(u32 timer) {
    auto it = std::find_if(timers.begin(), timers.end(), [&](auto& t) { return t.object == timer; });
    if (it == timers.end()) return false;
    timers.erase(it);
    wr<u8>(timer + 3, 0);
    return true;
}
bool dpc_queue(u32 dpc, u32 a1, u32 a2) {
    if (rd<u8>(dpc + 2)) return false;
    wr<u8>(dpc + 2, 1);
    w32(dpc + 0x14, a1);
    w32(dpc + 0x18, a2);
    dpcs.push_back(dpc);
    return true;
}
bool dpc_remove(u32 dpc) {
    auto it = std::find(dpcs.begin(), dpcs.end(), dpc);
    if (it == dpcs.end()) return false;
    dpcs.erase(it);
    wr<u8>(dpc + 2, 0);
    return true;
}
void interrupt_connect(const Interrupt& i) { interrupt_disconnect(i.object); interrupts.push_back(i); }
void interrupt_disconnect(u32 o) { std::erase_if(interrupts, [&](auto& i) { return i.object == o; }); }

static u32 irq_call(u32 fn, std::initializer_list<u32> args) {
    if (!irq_stack) irq_stack = pages_alloc(0x10000, 0, 0, kRam - 1, true);
    irq_ctx = {};
    irq_ctx.mem = mem;
    irq_ctx.fs = cur->c.fs;
    irq_ctx.fpcw = 0x27F;
    irq_ctx.mxcsr = 0x1F80;
    irq_ctx.r[DUKE_ESP] = irq_stack + 0xFF00;
    irq_ctx.host = cur;
    return guest_call(&irq_ctx, fn, args);
}

void service() {
    if (servicing || !cur) return;
    servicing = true;
    const u32 level = irql();
    for (int round = 0; round < 16; round++) {
        bool did = false;
        const u64 now = now_ns();
        if (tick_count_at) w32(tick_count_at, u32(now / 1000000));
        for (auto& d : devices)
            if (d.due <= now) { d.due = d.tick(now); }
        for (size_t i = 0; i < timers.size();) {
            if (timers[i].due > now) { i++; continue; }
            Timer t = timers[i];
            if (t.period) { timers[i].due = std::max(t.due + u64(t.period) * 1000000, now > 100000000 ? now - 100000000 : 0); i++; }
            else { timers.erase(timers.begin() + long(i)); wr<u8>(t.object + 3, 0); }
            signal(t.object, 1);
            if (t.dpc) dpc_queue(t.dpc, 0, 0);
            did = true;
        }
        if (cur->c.iflag)
            for (size_t i = 0; i < interrupts.size(); i++) {
                const Interrupt in = interrupts[i];
                if (!(irq_lines >> (in.vector - 0x30) & 1) || level >= in.irql) continue;
                irql_set(in.irql);
                irq_call(in.isr, {in.object, in.context});
                irql_set(level);
                did = true;
            }
        if (level < 2)
            while (!dpcs.empty()) {
                const u32 d = dpcs.front();
                dpcs.pop_front();
                wr<u8>(d + 2, 0);
                irql_set(2);
                w32(cur->c.fs + 0x50, 1);
                irq_call(r32(d + 0x0C), {d, r32(d + 0x10), r32(d + 0x14), r32(d + 0x18)});
                w32(cur->c.fs + 0x50, 0);
                irql_set(level);
                did = true;
            }
        for (Thread* t : threads)
            if (t->state == Thread::Waiting) {
                if (t->alertable && !t->apcs.empty()) { make_ready(t); t->wait_status = kStatusUserApc; }
                else if (t->wake_at <= now) { make_ready(t); t->wait_status = kStatusTimeout; }
            }
        if (!did) break;
    }
    servicing = false;
}

void poll_from_guest(DukeCtx* c) {
    *poll_flag = 0;
    if (quit) { std::unique_lock l(m); ended = true; end_cv.notify_all(); park(l); }
    if (servicing || c == &irq_ctx) return;
    wake = false;
    service();
    reschedule(now_ns() - cur->ran_at > 10000000);
}

void catch_crashes();
void run(const Program& p) {
    catch_crashes();
    Thread* t = create_thread(p.entry, 0, 0, std::max(p.stack, 0x10000u), 0, false);
    std::thread ticker([] {
        while (!quit) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
            *poll_flag = 1;
        }
    });
    {
        std::unique_lock l(m);
        cur = t;
        t->state = Thread::Running;
        t->go = true;
        t->cv.notify_one();
        end_cv.wait(l, [] { return ended; });
    }
    ticker.join();
}

}  // namespace duke
namespace duke { void sleep_until(u64 ns) { wait({}, false, false, ns); } }
