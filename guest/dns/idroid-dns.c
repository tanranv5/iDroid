// SPDX-License-Identifier: GPL-3.0-or-later

// DNS-SD getaddrinfo requests from Network.framework. The Android resolver uses
// the active network's DNS settings, including Private DNS.
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static dispatch_queue_t state_queue;
static dispatch_semaphore_t inflight_sem;
static void answer(xpc_connection_t peer, xpc_object_t request, xpc_object_t active);

int main(void) {
  state_queue = dispatch_queue_create("dev.idroid.dns.requests", DISPATCH_QUEUE_SERIAL);
  inflight_sem = dispatch_semaphore_create(32);
  xpc_connection_t listener = mach_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_object_t active = xpc_dictionary_create(NULL, NULL, 0);
    xpc_connection_set_target_queue(peer, state_queue);
    xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
      if (xpc_get_type(request) == XPC_TYPE_DICTIONARY) {
        answer(peer, request, active);
      } else if (xpc_get_type(request) == XPC_TYPE_ERROR) {
        xpc_dictionary_set_bool(active, "_closed", true);
        if (request == XPC_ERROR_CONNECTION_INVALID) xpc_release(active);
      }
    });
    xpc_connection_resume(peer);
  });
  xpc_connection_resume(listener);
  dispatch_main();
}

static void add_record(xpc_object_t results, const char* name, int type, const void* addr) {
  xpc_object_t rr = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(rr, "flags", 2);
  xpc_dictionary_set_uint64(rr, "rclass", 1);
  xpc_dictionary_set_uint64(rr, "interface_index", 0);
  xpc_dictionary_set_int64(rr, "error", addr ? 0 : -65554);
  xpc_dictionary_set_data(rr, "rdata", addr ? addr : "", addr ? 4 : 0);
  xpc_dictionary_set_uint64(rr, "rtype", type);
  xpc_dictionary_set_string(rr, "rname", name);
  xpc_dictionary_set_uint64(rr, "rprotocol", 1);
  xpc_array_append_value(results, rr);
  xpc_release(rr);
}

static void answer(xpc_connection_t peer, xpc_object_t request, xpc_object_t active) {
  const char* command = xpc_dictionary_get_string(request, "command");
  xpc_object_t params = xpc_dictionary_get_value(request, "params");
  const char* host = params && xpc_get_type(params) == XPC_TYPE_DICTIONARY ?
      xpc_dictionary_get_string(params, "hostname") : NULL;
  size_t host_len = host ? strlen(host) : 0;
  int lookup = command && !strcmp(command, "getaddrinfo") && host_len && host_len <= 254;
  uint64_t req_id = xpc_dictionary_get_uint64(request, "id");
  char key[21];
  snprintf(key, sizeof key, "%llu", (unsigned long long)req_id);
  if (command && !strcmp(command, "stop")) xpc_dictionary_set_value(active, key, NULL);
  if (lookup) xpc_dictionary_set_value(active, key, request);
  xpc_object_t reply = xpc_dictionary_create_reply(request);
  if (reply) {
    xpc_dictionary_set_int64(reply, "error", lookup || (command && !strcmp(command, "stop")) ? 0 : -65544);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }
  if (!lookup) return;
  int want_https = xpc_dictionary_get_value(params, "service_scheme") != NULL;
  xpc_retain(request);
  xpc_retain(active);
  xpc_retain(peer);
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
    uint32_t addresses[16] = {0};
    size_t len = 0;
    if (dispatch_semaphore_wait(inflight_sem, dispatch_time(DISPATCH_TIME_NOW, 5ll * NSEC_PER_SEC)) == 0) {
      len = sizeof addresses;
      if (sysctlbyname("net.idroid.resolve4", addresses, &len, (void*)host, host_len) || !addresses[0]) len = 0;
      dispatch_semaphore_signal(inflight_sem);
    }
    char name[256];
    snprintf(name, sizeof name, "%s%s", host, host[host_len - 1] == '.' ? "" : ".");
    xpc_object_t results = xpc_array_create(NULL, 0);
    if (want_https) add_record(results, name, 65, NULL);
    add_record(results, name, 28, NULL);
    if (!len) add_record(results, name, 1, NULL);
    for (size_t i = 0; i < len / 4; ++i) add_record(results, name, 1, &addresses[i]);
    xpc_object_t event = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(event, "id", req_id);
    xpc_dictionary_set_value(event, "results", results);
    xpc_release(results);
    dispatch_async(state_queue, ^{
      char result_key[21];
      snprintf(result_key, sizeof result_key, "%llu", (unsigned long long)req_id);
      if (!xpc_dictionary_get_bool(active, "_closed") &&
          xpc_dictionary_get_value(active, result_key) == request) {
        xpc_dictionary_set_value(active, result_key, NULL);
        xpc_connection_send_message(peer, event);
      }
      xpc_release(event);
      xpc_release(request);
      xpc_release(active);
      xpc_release(peer);
    });
  });
}
