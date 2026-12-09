// SPDX-License-Identifier: GPL-3.0-or-later

// A port in several port sets: CFRunLoop puts its wake-up port into the set of every mode,
// so a message has to wake a receiver on any of them, and leaving one set must leave the
// others alone.
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static mach_port_t g_set_a;
static int g_got;

static kern_return_t send_to(mach_port_t port, int id) {
  mach_msg_header_t h = {0};
  h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
  h.msgh_size = sizeof h;
  h.msgh_remote_port = port;
  h.msgh_id = id;
  return mach_msg(&h, MACH_SEND_MSG, sizeof h, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

// Receives one message on `from` within `ms`; its id, or -1.
static int receive_on(mach_port_t from, int ms) {
  struct { mach_msg_header_t h; mach_msg_trailer_t t; } m;
  kern_return_t kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, from, ms, MACH_PORT_NULL);
  return kr == KERN_SUCCESS ? m.h.msgh_id : -1;
}

static void* waiter(void* arg) {
  (void)arg;
  g_got = receive_on(g_set_a, 3000);
  return NULL;
}

static int sets_of(mach_port_t port) {
  mach_port_status_t st;
  mach_msg_type_number_t n = MACH_PORT_RECEIVE_STATUS_COUNT;
  if (mach_port_get_attributes(mach_task_self(), port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&st, &n)) return -1;
  return (int)st.mps_pset;
}

int main(void) {
  mach_port_t self = mach_task_self(), port, set_b, set_c;
  int bad = 0;
  mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &port);
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &g_set_a);
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &set_b);
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &set_c);

  // A receiver waits on set A; the port then joins set B as well; a message wakes A's.
  bad |= mach_port_insert_member(self, port, g_set_a) != KERN_SUCCESS;
  pthread_t th;
  pthread_create(&th, NULL, waiter, NULL);
  usleep(200000);
  bad |= mach_port_insert_member(self, port, set_b) != KERN_SUCCESS;
  bad |= sets_of(port) != 2;
  bad |= send_to(port, 100) != KERN_SUCCESS;
  pthread_join(th, NULL);
  printf("receiver on the first set got %d\n", g_got);
  bad |= g_got != 100;

  // A queued message is seen through either set, and by one receiver only.
  bad |= send_to(port, 101) != KERN_SUCCESS;
  bad |= receive_on(set_b, 100) != 101;
  bad |= receive_on(g_set_a, 50) != -1;

  // Leaving B leaves A; leaving a set it is not in is an error.
  bad |= mach_port_extract_member(self, port, set_b) != KERN_SUCCESS;
  bad |= mach_port_extract_member(self, port, set_b) != KERN_NOT_IN_SET;
  bad |= sets_of(port) != 1;
  bad |= send_to(port, 102) != KERN_SUCCESS;
  bad |= receive_on(set_b, 50) != -1;
  bad |= receive_on(g_set_a, 100) != 102;

  // move_member takes it out of every set and into one.
  bad |= mach_port_insert_member(self, port, set_b) != KERN_SUCCESS;
  bad |= mach_port_move_member(self, port, set_c) != KERN_SUCCESS;
  bad |= sets_of(port) != 1;
  bad |= send_to(port, 103) != KERN_SUCCESS;
  bad |= receive_on(g_set_a, 50) != -1;
  bad |= receive_on(set_b, 50) != -1;
  bad |= receive_on(set_c, 100) != 103;
  bad |= mach_port_move_member(self, port, MACH_PORT_NULL) != KERN_SUCCESS;
  bad |= sets_of(port) != 0;

  // A set that goes away takes no port with it; many members fit in one set.
  bad |= mach_port_insert_member(self, port, set_b) != KERN_SUCCESS;
  bad |= mach_port_mod_refs(self, set_b, MACH_PORT_RIGHT_PORT_SET, -1) != KERN_SUCCESS;
  bad |= sets_of(port) != 0;
  mach_port_t many[200];
  for (int i = 0; i < 200; ++i) {
    mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &many[i]);
    bad |= mach_port_insert_member(self, many[i], set_c) != KERN_SUCCESS;
  }
  bad |= send_to(many[199], 104) != KERN_SUCCESS;
  bad |= receive_on(set_c, 100) != 104;
  // A port that dies leaves its sets.
  mach_port_urefs_t refs;
  bad |= mach_port_get_refs(self, set_c, MACH_PORT_RIGHT_PORT_SET, &refs) || refs != 1;
  bad |= mach_port_get_refs(self, many[0], MACH_PORT_RIGHT_SEND, &refs) || refs != 0;
  bad |= mach_port_insert_right(self, many[0], many[0], MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS;
  bad |= mach_port_get_refs(self, many[0], MACH_PORT_RIGHT_SEND, &refs) || refs != 1;
  bad |= mach_port_mod_refs(self, many[0], MACH_PORT_RIGHT_RECEIVE, -1) != KERN_SUCCESS;
  bad |= mach_port_get_refs(self, many[0], MACH_PORT_RIGHT_SEND, &refs) || refs != 0;
  bad |= mach_port_get_refs(self, many[0], MACH_PORT_RIGHT_DEAD_NAME, &refs) || refs != 1;
  bad |= send_to(many[1], 105) != KERN_SUCCESS;
  bad |= receive_on(set_c, 100) != 105;

  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
