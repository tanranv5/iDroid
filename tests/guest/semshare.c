// SPDX-License-Identifier: GPL-3.0-or-later

// WebKit wakes a renderer in another task using a transferred semaphore.
#include <mach/mach.h>
#include <mach/semaphore.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static void* wait_for_all(void* arg) {
  semaphore_t sem = (semaphore_t)(uintptr_t)arg;
  return (void*)(uintptr_t)semaphore_timedwait(sem, (mach_timespec_t){3, 0});
}

static void* wait_for_destroy(void* arg) {
  semaphore_t sem = (semaphore_t)(uintptr_t)arg;
  return (void*)(uintptr_t)semaphore_timedwait(sem, (mach_timespec_t){3, 0});
}

int main(void) {
  semaphore_t sem;
  if (semaphore_create(mach_task_self(), &sem, SYNC_POLICY_FIFO, -1) != KERN_INVALID_VALUE) return 1;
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
      semaphore_timedwait(sem, (mach_timespec_t){0, 0}) != KERN_OPERATION_TIMED_OUT) return 1;

  // semaphore_signal_all wakes every current waiter without leaving excess count behind.
  pthread_t t1, t2;
  if (pthread_create(&t1, NULL, wait_for_all, (void*)(uintptr_t)sem) ||
      pthread_create(&t2, NULL, wait_for_all, (void*)(uintptr_t)sem)) return 1;
  usleep(50000);
  if (semaphore_signal_all(sem) != KERN_SUCCESS) return 1;
  void *r1 = NULL, *r2 = NULL;
  pthread_join(t1, &r1);
  pthread_join(t2, &r2);
  if ((kern_return_t)(uintptr_t)r1 != KERN_SUCCESS ||
      (kern_return_t)(uintptr_t)r2 != KERN_SUCCESS ||
      semaphore_timedwait(sem, (mach_timespec_t){0, 0}) != KERN_OPERATION_TIMED_OUT) return 1;

  // Destroying a semaphore wakes waiting threads with KERN_TERMINATED.
  pthread_t t3;
  if (pthread_create(&t3, NULL, wait_for_destroy, (void*)(uintptr_t)sem)) return 1;
  usleep(50000);
  if (semaphore_destroy(mach_task_self(), sem) != KERN_SUCCESS) return 1;
  void* r3 = NULL;
  pthread_join(t3, &r3);
  if ((kern_return_t)(uintptr_t)r3 != KERN_TERMINATED) return 1;
  puts("done");
  return 0;
}
