// The console has one processor. Every guest thread is a host thread, but only the one holding the baton runs;
// the scheduler hands it over where the Xbox kernel would: when a thread blocks, when a more important one wakes,
// and when a time slice ends.
#pragma once
#include <dukebox/runtime.h>

#include <atomic>
#include <condition_variable>
#include <csetjmp>
#include <deque>
#include <mutex>
#include <thread>

namespace duke {

enum : u32 {
    kStatusSuccess = 0, kStatusUserApc = 0xC0, kStatusAlerted = 0x101, kStatusTimeout = 0x102, kStatusPending = 0x103,
    kStatusNoMoreFiles = 0x80000006, kStatusInvalidHandle = 0xC0000008, kStatusInvalidParameter = 0xC000000D, kStatusNoSuchFile = 0xC000000F,
    kStatusEndOfFile = 0xC0000011, kStatusNoMemory = 0xC0000017, kStatusNotSupported = 0xC00000BB, kStatusObjectNameNotFound = 0xC0000034, kStatusNameCollision = 0xC0000035,
    kStatusPathNotFound = 0xC000003A, kStatusAccessDenied = 0xC0000022, kStatusNotImplemented = 0xC0000002, kStatusNotADirectory = 0xC0000103,
    kStatusIsADirectory = 0xC00000BA, kStatusDirectoryNotEmpty = 0xC0000101,
};

// Types in DISPATCHER_HEADER
enum : u8 { kEventNotification = 0, kEventSync = 1, kMutant = 2, kSemaphore = 5, kThreadObject = 6, kTimerNotification = 8, kTimerSync = 9 };

struct Apc { u32 routine, context, iosb; };

struct Thread {
    enum State { Ready, Running, Waiting, Dead } state = Ready;
    DukeCtx c{};
    u32 id = 0, object = 0, stack = 0, stack_size = 0;  // object: guest KTHREAD
    u32 start = 0, arg1 = 0, arg2 = 0;
    int priority = 8, suspended = 0;
    // what it waits for
    std::vector<u32> objects;
    bool wait_all = false, alertable = false;
    u64 wake_at = ~0ull;
    u32 wait_status = 0;
    std::deque<Apc> apcs;
    u64 ran_at = 0;     // when it last got the processor
    u64 order = 0;      // among equals, the lowest goes first
    std::condition_variable cv;
    bool go = false;
    std::thread host;
    std::jmp_buf way_out;            // back to the host thread's start
    std::atomic<bool> gone{false};
};

Thread* current();
Thread* create_thread(u32 start, u32 arg1, u32 arg2, u32 stack_bytes, u32 tls_bytes, bool suspended);
[[noreturn]] void end_thread(u32 status);
Thread* thread_of(u32 object);
int resume_thread(Thread* t);   // returns the previous suspend count
int suspend_thread(Thread* t);

// Waits on guest dispatcher objects. timeout: absolute now_ns, ~0 for never.
u32 wait(const std::vector<u32>& objects, bool all, bool alertable, u64 timeout);
void signal(u32 object, s32 state);  // sets the state and wakes whoever that satisfies
void reschedule(bool rotate = false);  // gives way to a more important ready thread (rotate: or an equal one)

void timer_set(u32 timer, u64 due, u32 period_ms, u32 dpc);
bool timer_cancel(u32 timer);
bool dpc_queue(u32 dpc, u32 a1, u32 a2);
bool dpc_remove(u32 dpc);

struct Interrupt { u32 object, isr, context, vector, irql; };
void interrupt_connect(const Interrupt& i);
void interrupt_disconnect(u32 object);
u32 irql();
u32 irql_set(u32 level);

// Looks after everything that is due: devices, timers, interrupts, deferred calls.
void service();
void poll_from_guest(DukeCtx* c);
u64 system_time();  // 100 ns units since 1601

extern u32 tick_count_at;  // guest address of KeTickCount

}  // namespace duke
