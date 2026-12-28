/*
 * Hosted OS platform abstraction layer (runtime/cev_os.c).
 *
 * Single translation unit aggregating cohesive modules under runtime/os/ so
 * user builds spawn a single compiler invocation, keep internal helpers static
 * with full cross-module inlining, and preserve external build compatibility.
 */

#include "os/os_internal.h"
#include "os/os_mem.c"
#include "os/os_sched.c"
#include "os/os_fs.c"
#include "os/os_pool.c"
#include "os/os_io_uring.c"
#include "os/os_io_iocp.c"
#include "os/os_io.c"
#include "os/os_signal.c"
#include "os/os_lifecycle.c"
#include "os/os_print.c"
#include "os/os_process.c"
