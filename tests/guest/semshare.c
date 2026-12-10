// SPDX-License-Identifier: GPL-3.0-or-later

// WebKit wakes a renderer in another task using a transferred semaphore.
#include <mach/mach.h>
#include <mach/semaphore.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  semaphore_t sem;
  if (semaphore_create(mach_task_self(), &sem, SYNC_POLICY_FIFO, 0) ||
      task_set_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, sem)) return 1;
  pid_t child = fork();
  if (child < 0) return 1;
  if (!child) {
    mach_port_t inherited;
    if (task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &inherited)) _exit(1);
    _exit(semaphore_signal(inherited) != KERN_SUCCESS);
  }
  int status;
  if (semaphore_timedwait(sem, (mach_timespec_t){3, 0}) ||
      waitpid(child, &status, 0) != child || status ||
      semaphore_timedwait(sem, (mach_timespec_t){0, 0}) != KERN_OPERATION_TIMED_OUT ||
      semaphore_destroy(mach_task_self(), sem)) return 1;
  puts("done");
  return 0;
}
