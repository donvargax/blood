// The program that loads the library `suspend libdemo` builds. It provides the few `blood_sm_*`
// functions the compiled export calls when it waits. The host starts two
// calls on one thread and resumes each when its time has passed. It exits 0 only when both were
// pending at once and the shorter one, started second, ended first.
#include <dlfcn.h>
#include <inttypes.h>
#include <stdint.h>
#include <poll.h>
#include <stdio.h>
#include <time.h>
#include <string.h>

typedef struct {
  void *machine; // the paused state machine; 0 when the call is not pending
  struct pollfd *fds;
  uint64_t n;
  int recheck;
  uint64_t due; // when to resume it, in ms
} Call;

static _Thread_local Call *current;

static uint64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void *blood_sm_current(void) { return current->machine; }
void blood_sm_set(void *machine) { current->machine = machine; }

// 0 means ready, 1 asks for a second readiness check and 2 waits once.
// Descriptors remain in the suspended frame until the host resumes it.
uint8_t blood_sm_wait_poll(struct pollfd *fds, uint64_t n, int64_t timeout_ms) {
  if (!timeout_ms || (n && poll(fds, n, 0))) return 0;
  if (current->recheck == 2) {
    current->recheck = 0;
    return 0;
  }
  current->n = n;
  current->fds = fds;
  current->due = timeout_ms < 0 ? UINT64_MAX : now_ms() + timeout_ms;
  if (current->recheck == 1) {
    current->recheck = 2;
    return 1;
  }
  return 2;
}

static int await_call(Call *call) {
  uint64_t t = now_ms();
  int ms = call->due == UINT64_MAX ? -1 : call->due > t ? (int)(call->due - t) : 0;
  return poll(call->fds, call->n, ms);
}

static int run_export(void *lib, const char *name, uint64_t expected, int pauses, int plain) {
  uint64_t (*run)(uint64_t) = dlsym(lib, name);
  int32_t (*trapped)(void) = dlsym(lib, "blood_cdylib_last_trap");
  if (!run || !trapped) return 1;
  Call call = {.recheck = !strcmp(name, "app_repeat")};
  current = &call;
  int turns = 0, fired = 0;
  uint64_t value = run(10);
  while (!trapped() && call.machine) {
    int ready = await_call(&call);
    if (ready < 0) return 1;
    fired += ready;
    turns++;
    value = run(10);
  }
  int failed = trapped() != 0;
  int ok = !call.machine && turns == (plain ? 0 : pauses) && value == expected;
  ok = ok && failed == !strcmp(name, "app_fail");
  if (!plain && !strcmp(name, "app_notify")) ok = ok && fired == 1;
  printf("%s pauses=%d events=%d value=%" PRIu64 " trapped=%d %s\n",
         name, turns, fired, value, failed, ok ? "ok" : "failed");
  return !ok;
}

// What the library was built by: stock Blood, or the fork without or with
// --loop-checks.
typedef enum { STOCK, UNCHECKED, CHECKED } Build;

// Sets this thread's loop-check flag. With checks, the first one refuses the call,
// clears the flag, and the next call has to answer. Without, nothing reads the
// flag: the call answers and leaves it set.
static int run_over_budget(void *lib, const char *name, uint64_t expected,
                           Build build) {
  uint64_t (*run)(uint64_t) = (uint64_t (*)(uint64_t))dlsym(lib, name);
  int32_t (*trapped)(void) = (int32_t (*)(void))dlsym(lib, "blood_cdylib_last_trap");
  uint64_t *(*flag)(void) = (uint64_t *(*)(void))dlsym(lib, "blood_cpu_flag_addr");
  if (!run || !trapped || !flag) return 1;
  Call call = {0};
  current = &call;
  *flag() = 1;
  uint64_t refused = run(10);
  int first = trapped() != 0;
  uint64_t value = run(10);
  int ok = !trapped() && value == expected && !call.machine;
  if (build == CHECKED)
    ok = ok && first && refused == 0 && *flag() == 0;
  else
    ok = ok && !first && refused == expected && *flag() == 1;
  *flag() = 0;
  printf("%s checks=%d trapped=%d then value=%" PRIu64 " %s\n", name,
         build == CHECKED, first, value, ok ? "ok" : "failed");
  return !ok;
}

static int exercise(void *lib, Build build) {
  int plain = build == STOCK;
  int failed = run_export(lib, "app_repeat", 42, 2, plain);
  failed |= run_export(lib, "app_sleep", 10, 1, plain);
  failed |= run_export(lib, "app_flag", 10, 1, plain);
  failed |= run_export(lib, "app_indirect", 21, 2, plain);
  failed |= run_export(lib, "app_notify", 10, 1, plain);
  failed |= run_export(lib, "app_fail", 0, 1, plain);
  failed |= run_export(lib, "app_wait", 20, 1, plain);
  if (!plain) { // stock Blood has no blood_cpu_flag_addr
    failed |= run_over_budget(lib, "app_count", 45, build);
    failed |= run_over_budget(lib, "app_count_nested", 45, build);
    failed |= run_over_budget(lib, "app_count_std", 14, build);
  }
  return failed;
}

int main(int argc, char **argv) {
  if (argc != 2 && argc != 3) {
    fprintf(stderr, "usage: host LIBRARY [CASE|--plain|--checked]\n");
    return 2;
  }
  void *library = dlopen(argv[1], RTLD_NOW);
  if (!library) {
    fprintf(stderr, "%s\n", dlerror());
    return 1;
  }
  Build build = UNCHECKED;
  if (argc == 3 && !strcmp(argv[2], "--plain"))
    build = STOCK;
  if (argc == 3 && !strcmp(argv[2], "--checked"))
    build = CHECKED;
  if (argc == 3 && build == UNCHECKED) {
    uint8_t (*run)(const char *, uint64_t) = dlsym(library, "wait_case");
    int32_t (*trapped)(void) = dlsym(library, "blood_cdylib_last_trap");
    const char *(*message)(void) = dlsym(library, "blood_last_trap_msg");
    if (!run || !trapped || !message)
      return 2;
    Call call = {0};
    current = &call;
    uint8_t result = run(argv[2], strlen(argv[2]));
    if (trapped()) {
      fprintf(stderr, "%s\n", message());
      return 101;
    }
    return call.machine ? 1 : result;
  }
  uint64_t (*wait)(uint64_t) = (uint64_t (*)(uint64_t))dlsym(library, "app_wait");
  int32_t (*paused)(void) = (int32_t (*)(void))dlsym(library, "blood_sm_path");
  if (build == STOCK && wait) {
    Call plain = {0};
    current = &plain;
    uint64_t start = now_ms();
    if (wait(300) != 600 || plain.machine || wait(100) != 200 || plain.machine)
      return 1;
    printf("two synchronous calls finished after %" PRIu64 " ms\n", now_ms() - start);
    return exercise(library, STOCK);
  }
  if (!wait || !paused || paused() != 1) {
    fprintf(stderr, "the library was not built as a state machine\n");
    return 1;
  }

  const uint64_t ms[2] = {300, 100};
  const char *name[2] = {"A", "B"};
  Call call[2] = {{0}, {0}};
  uint64_t began = now_ms();
  for (int i = 0; i < 2; i++) {
    current = &call[i];
    wait(ms[i]);
    printf("%s (%" PRIu64 " ms): returned at %" PRIu64 " ms, %s\n", name[i], ms[i], now_ms() - began,
           call[i].machine ? "pending" : "finished");
    if (!call[i].machine)
      return 1;
  }
  int first = -1;
  while (call[0].machine || call[1].machine) {
    int i = !call[0].machine || (call[1].machine && call[1].due < call[0].due);
    if (await_call(&call[i]) < 0) return 1;
    current = &call[i];
    uint64_t answer = wait(ms[i]);
    if (call[i].machine)
      continue;
    printf("%s: resumed, answered %" PRIu64 " at %" PRIu64 " ms\n", name[i], answer, now_ms() - began);
    if (answer != 2 * ms[i])
      return 1;
    if (first < 0)
      first = i;
  }
  return first != 1 || exercise(library, build);
}
