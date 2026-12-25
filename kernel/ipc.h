// SPDX-License-Identifier: GPL-3.0-or-later

// Mach IPC: ports, port sets, rights in the task's name space, messages and their
// queues, mk_timer ports. One task for now (P1); everything is reachable through ids
// rather than pointers so the tables can move to memory shared between processes (P2).
#pragma once
#include <cstdint>

#include "mig.h"
#include "trap.h"

namespace idroid::ipc {

// Fixed names of this task's kernel-object ports (as XNU hands them out at exec).
inline constexpr uint32_t kTaskName = 0x103;
inline constexpr uint32_t kHostName = 0x203;
inline constexpr uint32_t kHostPrivName = 0x303;
inline constexpr uint32_t kClockName = 0x403;

inline constexpr int kMaxTasks = 512;
void processor_set_counts(uint32_t& tasks, uint32_t& threads);
bool port_space_basic_info(int t, uint32_t& table_size, uint32_t& inuse);

// Creates the shared IPC tables (in the shared arena) and the first task.
void init(int32_t pid);
int current_task();
// Subscribe the current task to remote fileport releases. Returns its slot or -1.
int watch_fileports();
void notify_fileport_drop(int task);

// Processes: a new task for a spawned child (inherits the parent's special ports), the
// switch to it in the new process, and its teardown when the process ends.
// The guest pid of task t (-1: none).
int32_t pid_of_task(int t);
int task_create_for_spawn(int32_t pid, int parent_task);
void become_task(int task);
// Process swapping (swap_in.cpp): a task whose process is swapped out, whether something has
// wanted it since (a message, a signal), and its earliest armed mk_timer (mach absolute time,
// UINT64_MAX: none).
void task_set_swapped(int t, bool on);
bool task_take_wanted(int t);
// The processes the person waits on (proc.cpp's boot_path_pids), and when one of them last sent
// a message to `pid`'s task (CLOCK_MONOTONIC ns; 0: never).
void set_vip_pids(const int32_t* pids, int n);
// Ports holding messages that `pid` sent and nobody has received yet, with who should: what a
// process that is not getting on waits for. Returns how many ports.
// `rpids` (room for `rcap`): the distinct receivers among them (launchd too), nobody left out.
int describe_unread_from(int32_t pid, char* out, size_t cap, int32_t* rpids = nullptr, int* nrpids = nullptr,
                         int rcap = 0);
int64_t vip_in_ns(int32_t pid);
int64_t event_in_ns(int32_t pid);  // when launchd or UserEventAgent last sent it a message (0: never)
void task_set_wanted(int t);
uint64_t task_next_timer(int t);
// A late reaper must not destroy another process that reused the slot.
void task_destroy(int task, int32_t pid);
// A send right to task t's task port, inserted into this task's space; with a pid, only
// while task t is that process's (0 when it is not).
uint32_t task_port_name(int task, int32_t pid = -1);
// Task special ports (TASK_BOOTSTRAP_PORT 4, ...): get inserts a send right into this
// task's space; set takes a name from this task's space.
int special_port_get(int task, int which, uint32_t* name);
int special_port_set(int task, int which, uint32_t name);
// Host special ports (HOST_PORT 1, HOST_PRIV_PORT 2, others set by launchd).
int host_special_get(int which, uint32_t* name);
int host_special_set(int which, uint32_t name);
// Registered ports (mach_ports_register/lookup, posix_spawn PSPA_REGISTERED_PORTS).
int registered_get(int task, int which, uint32_t* name);
int registered_set(int task, int which, uint32_t name);

uint32_t semaphore_create(int32_t value);
uint64_t semaphore_destroy(uint32_t name);
uint64_t semaphore_signal(uint32_t name, bool all);
// timeout_ns < 0: forever. Returns KERN_SUCCESS or KERN_OPERATION_TIMED_OUT.
uint64_t semaphore_wait(uint32_t name, int64_t timeout_ns);
// How many threads are in semaphore_wait on it, asleep or about to be (tests/host); -1: no semaphore.
int semaphore_waiters(uint32_t name);

// Mach eventlinks: a pair of ends, a send right to each in the caller's space.
void eventlink_create(uint32_t names[2]);
// Ends the eventlink: both ends stay ports, and their waits and signals return KERN_TERMINATED.
// Consumes the send right `name` holds, as mach_eventlink_destroy does.
uint64_t eventlink_destroy(uint32_t name);
// How a thread is associated with an end: none (disassociates), the one thread, or
// whichever thread waits (MELA_OPTION_ASSOCIATE_ON_WAIT). KERN_TERMINATED once it ended.
inline constexpr uint8_t kEventlinkNoThread = 0, kEventlinkThread = 1, kEventlinkOnWait = 2;
uint64_t eventlink_associate(uint32_t name, uint8_t mode);
// Counts one on the other end and wakes its waiter.
uint64_t eventlink_signal(uint32_t name);
// Waits until this end's count is past *count (after signaling the other end, with
// `signal`), and sets *count to it (timed out: to the count it had when the wait began).
// timeout_ns < 0: forever; 0: not at all. Returns a kern_return_t: 0, KERN_INVALID_ARGUMENT
// (no thread associated), KERN_OPERATION_TIMED_OUT or KERN_TERMINATED.
uint64_t eventlink_wait(uint32_t name, uint64_t* count, bool signal, int64_t timeout_ns);

// A new kernel-object port (thread, semaphore, ...) with a send right in the task's
// space; returns its name.
uint32_t kobject_port(mig::Kobj kind, uint64_t data);
// A send right to the one port of the registry entry `node` (kernel/iokit.cpp's index); returns
// its name, which a task that has one already keeps.
uint32_t io_object_port(uint32_t node);
// Ends the kernel object of this task that `name` stands for (a thread, a semaphore).
void kobject_destroy(uint32_t name);
// The kernel object behind a name (kNone if it is not one).
mig::Kobj kobject_of(uint32_t name, uint64_t* data = nullptr);
// Stable identity of an alive `kind` kernel object owned by this task behind `name` (0 if not).
uint64_t kobject_key(uint32_t name, mig::Kobj kind);
// Inserts a send right in this task's space to the alive `kind` kernel object identified
// by `key` (returns its name, or 0 if it is no longer alive in this task).
uint32_t kobject_copyout_send(uint64_t key, mig::Kobj kind);

// mach_msg return codes.
enum : uint32_t {
  MACH_MSG_SUCCESS = 0,
  MACH_SEND_INVALID_DATA = 0x10000002,
  MACH_SEND_INVALID_DEST = 0x10000003,
  MACH_SEND_TIMED_OUT = 0x10000004,
  MACH_SEND_INVALID_RIGHT = 0x1000000a,
  MACH_SEND_INVALID_HEADER = 0x10000010,
  MACH_RCV_INVALID_NAME = 0x10004002,
  MACH_RCV_TIMED_OUT = 0x10004003,
  MACH_RCV_TOO_LARGE = 0x10004004,
  MACH_RCV_INTERRUPTED = 0x10004005,
  MACH_RCV_PORT_DIED = 0x10004009,
};

// Port rights (mach_port_type_t bits).
enum : uint32_t {
  TYPE_SEND = 1u << 16,
  TYPE_RECEIVE = 1u << 17,
  TYPE_SEND_ONCE = 1u << 18,
  TYPE_PORT_SET = 1u << 19,
  TYPE_DEAD_NAME = 1u << 20,
};

// --- name space -------------------------------------------------------------------
uint32_t port_allocate(uint32_t right);  // MACH_PORT_RIGHT_RECEIVE 1, PORT_SET 3, DEAD_NAME 4
uint32_t port_construct(uint64_t options_ptr, uint64_t context);
int port_destruct(uint32_t name, int32_t srdelta, uint64_t guard);
int port_deallocate(uint32_t name);
int port_mod_refs(uint32_t name, uint32_t right, int32_t delta);
int port_get_refs(int task, uint32_t name, uint32_t right, uint32_t* refs);
int port_insert_right(uint32_t name, uint32_t poly, uint32_t disposition);
int port_move_member(uint32_t member, uint32_t after);   // after = 0: remove from its set
int port_insert_member(uint32_t name, uint32_t pset);
int port_extract_member(uint32_t name, uint32_t pset);
int port_type(uint32_t name, uint32_t* type);
int port_request_notification(uint32_t name, int32_t msgid, uint32_t sync, uint32_t notify,
                              uint32_t disposition, uint32_t* previous);
int port_get_attributes(uint32_t name, int32_t flavor, uint64_t info, uint64_t count_ptr);
int port_set_attributes(uint32_t name, int32_t flavor, const int32_t* info, uint32_t count);
int port_get_context(uint32_t name, uint64_t* context);
int port_set_context(uint32_t name, uint64_t context);
bool port_is_receive(uint32_t name);

// --- messages ----------------------------------------------------------------------
// mach_msg2 in scalar form: the header comes in registers, the rest from `buf`.
struct MsgArgs {
  uint64_t options;  // mach_msg_option64_t
  uint32_t bits, send_size, remote, local, voucher, id;
  uint64_t buf;       // user message buffer (send data and receive area)
  uint32_t rcv_size;
  uint32_t rcv_name;
  uint64_t timeout_ms;
};
uint64_t mach_msg(trap::Ctx& c, const MsgArgs& m);

// The last message this thread sent to a port (not a kernel object), for the stack dump: a
// thread waiting on a reply is waiting on whoever holds that port's receive right.
struct LastSend {
  int64_t at_ns;      // CLOCK_MONOTONIC when it was sent (0: none yet)
  int32_t recv_pid;   // guest pid holding the receive right then (-1: none or in transit)
  uint32_t msg_id;    // msgh_id
  uint32_t backlog;   // messages queued on the port right after this one went in
};
const LastSend& last_send();

// The process budget's view of who waits for whom (proc.cpp). Messages waiting at the receive
// rights `names` of the calling task, such as the service ports launchd passes as a job's watch
// ports when it starts it: how many, and when the oldest was queued (CLOCK_MONOTONIC ns, 0: none).
// `from_senders`: of those, how many one of the guest pids `senders` sent.
int queued_at(const uint32_t* names, int n, int64_t* oldest_ns, const int32_t* senders = nullptr,
              int nsenders = 0, int* from_senders = nullptr);
// Whether one of the messages waiting there blocks what the person waits on: the main thread of
// SpringBoard, backboardd or an app opening sent it and waits for the reply, or a process answering
// such a message did.
// Returns the pid that sent it (0: none).
int32_t blocking_at(const uint32_t* names, int n);
// Task `task`, a process being started, is started for such a message from pid `asker`.
void start_serving(int task, int32_t asker);
// Around a sleep on a lock, a queue or a semaphore: if it is the main thread's, what the process's
// other threads wait for at services holds the person up too.
struct MainBlocked {
  MainBlocked();
  ~MainBlocked();
  MainBlocked(const MainBlocked&) = delete;
  MainBlocked& operator=(const MainBlocked&) = delete;
  const bool on;
  int64_t since_ns = 0;
};
// Whether guest pid `pid` is answering such a message or was started for one, or has just answered.
bool serves_blocking(int32_t pid);
// When guest pid `pid` last sent a message to one of those the person waits on (0: never).
int64_t vip_out_ns(int32_t pid);
// Remembers `label` as the job whose service ports the calling task's receive rights `names` are
// (launchd's watch ports at a spawn), for describe_unread_from.
void note_job_ports(const uint32_t* names, int n, const char* label);
// The job `label` now runs as guest pid `pid`.
void note_job_started(const char* label, int32_t pid);
// Messages queued since `since_ns` at the receive rights of guest pid `pid`, waiting to be read,
// and when the oldest message of any age still unread there was queued (0: none).
int waiting_for(int32_t pid, int64_t since_ns, int64_t* oldest_ns = nullptr, const int32_t* senders = nullptr,
                int nsenders = 0, int* from_senders = nullptr);

// Sends a message the kernel built (a MIG reply, a notification, a timer expiry) to
// `port_name` in the task's space with `disposition` (MOVE_SEND_ONCE, ...). `msg` is a
// complete message with header; port descriptors carry names in the task's space.
uint64_t kernel_send(uint32_t dest_name, uint32_t dest_disposition, const uint8_t* msg, uint32_t size,
                     uint64_t reply_notifier = 0);

// Create the initial notifier right in the kernel. kernel_send transfers it with
// the registration reply. The watcher holds a weak key.
uint64_t io_interest_create(uint32_t wake_port, uint64_t service_node);
void io_interest_cancel(uint64_t key);
bool io_interest_notify(uint64_t key, uint32_t msg_id, const void* body, uint32_t size);

// Receive readiness for kevent: does the port or port set have a message, and its size.
bool peek(uint32_t name, uint32_t* size, uint32_t* member_name = nullptr);
// Receives into buf (kevent's MACH_RCV_MSG); returns a mach_msg return code.
uint64_t receive_into(uint32_t name, uint64_t options, uint64_t buf, uint32_t size,
                      uint32_t* out_size, uint32_t* out_member = nullptr,
                      bool* out_more = nullptr);

// kevent hooks: a knote is told when its port or set gets a message.
using ReadyHook = void (*)(uint64_t cookie);
using ReadyBatchHook = void (*)(const uint64_t* cookies, int n);
void set_ready_hook(uint32_t name, ReadyHook hook, uint64_t cookie);
void set_ready_batch_hook(ReadyBatchHook hook);
void clear_ready_hook(uint32_t name);

// --- mk_timer ----------------------------------------------------------------------
uint32_t mk_timer_create();
int mk_timer_destroy(uint32_t name);
int mk_timer_arm(uint32_t name, uint64_t deadline_abs);
int mk_timer_cancel(uint32_t name, uint64_t* result_time);

}  // namespace idroid::ipc
