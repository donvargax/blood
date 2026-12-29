// The program that loads the library `suspend libdemo` builds. It provides the few `blood_sm_*`
// functions the library pass calls for one waiting export (../pass/blood_suspend_lib.cpp), starts two
// calls on one thread and resumes each when its time has passed. It exits 0 only when both were
// pending at once and the shorter one, started second, ended first.
#include <dlfcn.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct {
  void *machine; // the paused state machine; 0 when the call is not pending
  uint64_t result;
  uint64_t due; // when to resume it, in ms
} Call;

static Call *current;

static uint64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void *blood_sm_current(void) { return current->machine; }
void blood_sm_set(void *machine) { current->machine = machine; }
void *blood_sm_ret(void) { return &current->result; }
// What an export lends a call must outlive the export's frame. Freed with the process.
void *blood_sm_keep(uint64_t n) { return aligned_alloc(16, (n + 15) & ~(uint64_t)15); }
// No requests here, so there is never one to resume.
void *blood_sm_call_take(void) { return 0; }
// 2: suspend now, then make the poll without waiting.
uint8_t blood_sm_wait_poll(void *fds, uint64_t n, uint64_t timeout_ms) {
  (void)fds;
  (void)n;
  current->due = now_ms() + timeout_ms;
  return 2;
}

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: host LIBRARY\n");
    return 2;
  }
  void *library = dlopen(argv[1], RTLD_NOW);
  if (!library) {
    fprintf(stderr, "%s\n", dlerror());
    return 1;
  }
  uint64_t (*wait)(uint64_t) = (uint64_t (*)(uint64_t))dlsym(library, "app_wait");
  int32_t (*paused)(void) = (int32_t (*)(void))dlsym(library, "blood_sm_path");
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
    uint64_t t = now_ms();
    if (call[i].due > t) {
      uint64_t left = call[i].due - t;
      struct timespec sleep = {(time_t)(left / 1000), (long)(left % 1000) * 1000000};
      nanosleep(&sleep, 0);
    }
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
  return first == 1 ? 0 : 1;
}
