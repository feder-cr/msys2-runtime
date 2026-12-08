/* singlestep-unload.cc

   This file is part of Cygwin.

   This software is a copyrighted work licensed under the terms of the
   Cygwin license.  Please consult the file "CYGWIN_LICENSE" for details.

   Check that a program which loads the Cygwin DLL dynamically, lets it
   single-step a thread and then unloads it with FreeLibrary can still handle
   an exception of its own.

   The first time a signal reaches a thread that is running its own code,
   _cygtls::interrupt_now() single-steps the thread, which registers the
   vectored exception handler of the DLL.  That handler must be removed when
   the DLL is unloaded.  If it is not, it keeps pointing into unmapped memory,
   and the next exception raised in the process crashes it.

   The thread that loads the DLL cannot be the signal target: once
   msys_dll_init has returned, its TLS is removed from the thread list and it
   is not initialized, so a process-directed signal never picks it.  The
   spinning code therefore runs in a Cygwin pthread, which is initialized and
   is the only thread a signal can be delivered to.

   This program is built with MinGW and loads the DLL by itself, like cygload.
   The DLL path is its only argument.  It runs the test in a child process
   because cygrun turns a crash status such as 0xC0000005 into exit code 0,
   which automake counts as a pass.  The parent process never loads the DLL.
   It reads the real exit code of the child and passes it on.

   The test skips (exit code 77) when its precondition is not reached: the
   signal was not delivered to the spinning pthread within 10 seconds, or it
   was delivered on another thread.  In that case the handler was never
   registered and a clean exit means nothing.

   DIAGNOSTIC VERSION: the parent runs the child three times, with the modes
   alarm (the pthread calls alarm (1)), kill (the loading thread calls kill
   (getpid (), SIGALRM)) and pthread_kill (the loading thread calls
   pthread_kill (thread, SIGALRM)), and the pthread prints the state of the
   signal machinery of the DLL to stderr after its spin loop. */

#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Cygwin's struct itimerval on x86_64: four 8-byte longs.  */
struct cyg_itimerval
{
  long long it_interval_sec;
  long long it_interval_usec;
  long long it_value_sec;
  long long it_value_usec;
};

typedef void (*handler_t) (int);
typedef handler_t (*signal_fn) (int, handler_t);
typedef unsigned (*alarm_fn) (unsigned);
typedef void (*init_fn) (void);
typedef int (*pthread_create_fn) (void **, const void *, void *(*) (void *),
				  void *);
typedef int (*kill_fn) (int, int);
typedef int (*getpid_fn) (void);
typedef int (*pthread_kill_fn) (void *, int);
typedef int *(*errno_fn) (void);
typedef int (*sigpending_fn) (unsigned long long *);
typedef int (*pthread_sigmask_fn) (int, const unsigned long long *,
				   unsigned long long *);
typedef int (*getitimer_fn) (int, cyg_itimerval *);

#define SIGALRM_NUM 14
#define CYG_SIG_BLOCK 1
#define SKIP 77

static volatile DWORD handler_tid;
static volatile int got_signal;
static volatile DWORD spin_tid;
static volatile HANDLE spin_handle;
static alarm_fn alrm;
static sigpending_fn sigpending_p;
static pthread_sigmask_fn pthread_sigmask_p;
static getitimer_fn getitimer_p;
static bool alarm_mode;

/* Cygwin puts its TLS at the top of the stack of the thread that loads the
   DLL, and needs __CYGTLS_PADSIZE__ (12800) bytes there.  Reserve more than
   that before the CRT startup code runs, so that the TLS does not overwrite
   what the CRT keeps at the top of the stack.  The CRT calls exit() after
   main(), so this function never returns and the bytes the TLS overwrites
   are not needed again: nothing is backed up or restored.  */
extern "C" int mainCRTStartup ();

extern "C" int __stdcall
singlestep_unload_CRTStartup ()
{
  volatile char padding[32768];

  padding[0] = 0;
  int ret = mainCRTStartup ();
  padding[sizeof padding - 1] = 0;	/* keep the array alive */
  return ret;
}

static void
alarm_handler (int)
{
  handler_tid = GetCurrentThreadId ();
  got_signal = 1;
}

static void __attribute__ ((noinline))
do_throw ()
{
  throw 1;
}

/* Body of the Cygwin pthread.  It is the only pthread, so the process-directed
   SIGALRM goes to it.  It runs only our own code, so the signal is delivered
   through _cygtls::interrupt_now(), which single-steps the thread and
   registers the vectored exception handler.  */
static void *
spin_thread (void *)
{
  HANDLE self;

  /* Give the loading thread something to wait on, so that it can tell when
     this thread, including the thread-exit code of the DLL, has finished.  */
  if (!DuplicateHandle (GetCurrentProcess (), GetCurrentThread (),
			GetCurrentProcess (), &self, SYNCHRONIZE, FALSE, 0))
    return NULL;
  spin_tid = GetCurrentThreadId ();
  spin_handle = self;

  if (alarm_mode)
    alrm (1);

  /* Spin with no call into the DLL and no Windows call on every iteration.  */
  DWORD start = GetTickCount ();
  unsigned long n = 0;
  while (!got_signal)
    if ((++n & 0xfffff) == 0 && GetTickCount () - start > 10000)
      break;

  /* Diagnostics: the state of the signal machinery as seen by this thread.  */
  unsigned long long pending = 0;
  unsigned long long blocked = 0;
  if (sigpending_p)
    sigpending_p (&pending);
  if (pthread_sigmask_p)
    pthread_sigmask_p (CYG_SIG_BLOCK, NULL, &blocked);
  fprintf (stderr, "pthread: got_signal %d handler_tid %lu spin_tid %lu "
		   "pending 0x%llx blocked 0x%llx\n",
	   (int) got_signal, (unsigned long) handler_tid,
	   (unsigned long) spin_tid, pending, blocked);
  fflush (stderr);

  if (alarm_mode)
    {
      cyg_itimerval itv;
      memset (&itv, 0, sizeof itv);
      int ret = getitimer_p ? getitimer_p (0 /* ITIMER_REAL */, &itv) : -2;
      fprintf (stderr, "pthread: itimer it_value %lld s %lld us "
		       "(getitimer returned %d)\n",
	       itv.it_value_sec, itv.it_value_usec, ret);
      fflush (stderr);
    }

  return NULL;
}

/* Stack-dump watchdog.  It is a plain Win32 thread, so the DLL never
   initializes it, and it never calls into the DLL.  Some seconds after the
   pthread has started, it suspends every other thread of the process, walks
   its stack with the unwind data of the images and prints the frames as
   module+offset.  While a thread is suspended, only static arrays,
   RtlLookupFunctionEntry, RtlVirtualUnwind and VirtualQuery are used, so that
   no lock held by the suspended thread can block the walk.  */
#define DUMP_MAX_THREADS 64
#define DUMP_MAX_FRAMES 24

typedef HRESULT (WINAPI *get_thread_description_fn) (HANDLE, PWSTR *);

static DWORD loader_tid;
static DWORD dump_tids[DUMP_MAX_THREADS];
static unsigned dump_nthreads;
static DWORD64 dump_frames[DUMP_MAX_THREADS][DUMP_MAX_FRAMES];
static unsigned dump_nframes[DUMP_MAX_THREADS];

/* Return true if the 8 bytes at ADDR are committed and readable.  */
static bool
readable_qword (DWORD64 addr)
{
  MEMORY_BASIC_INFORMATION mbi;

  if (VirtualQuery (reinterpret_cast<LPCVOID> (addr), &mbi, sizeof mbi)
      != sizeof mbi)
    return false;
  if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
    return false;
  if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
		       | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
		       | PAGE_EXECUTE_WRITECOPY)))
    return false;
  return addr + 8 <= reinterpret_cast<DWORD64> (mbi.BaseAddress)
		     + mbi.RegionSize;
}

/* Walk the stack of the suspended thread described by CTX into FRAMES.
   Return the number of frames.  */
static unsigned
walk_stack (CONTEXT *ctx, DWORD64 *frames)
{
  unsigned n = 0;

  while (n < DUMP_MAX_FRAMES && ctx->Rip != 0)
    {
      frames[n++] = ctx->Rip;
      if (!readable_qword (ctx->Rsp))
	break;

      DWORD64 old_rsp = ctx->Rsp;
      DWORD64 imagebase = 0;
      PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry (ctx->Rip, &imagebase,
						     NULL);
      if (fn)
	{
	  PVOID handlerdata = NULL;
	  DWORD64 establisher = 0;
	  RtlVirtualUnwind (UNW_FLAG_NHANDLER, imagebase, ctx->Rip, fn, ctx,
			    &handlerdata, &establisher, NULL);
	}
      else
	{
	  ctx->Rip = *reinterpret_cast<DWORD64 *> (ctx->Rsp);
	  ctx->Rsp += 8;
	}
      if (ctx->Rsp <= old_rsp && ctx->Rip != 0)
	{
	  /* No progress: stop after recording this frame.  */
	  if (n < DUMP_MAX_FRAMES)
	    frames[n++] = ctx->Rip;
	  break;
	}
    }
  return n;
}

static DWORD WINAPI
watchdog_thread (void *)
{
  DWORD self_tid = GetCurrentThreadId ();

  /* Wait for the pthread to start, then give the hang time to develop.  */
  for (int i = 0; !spin_tid && i < 10000; i++)
    Sleep (1);
  Sleep (4000);

  /* Collect the thread ids first, before anything is suspended.  */
  HANDLE snap = CreateToolhelp32Snapshot (TH32CS_SNAPTHREAD, 0);
  if (snap != INVALID_HANDLE_VALUE)
    {
      THREADENTRY32 te;
      DWORD pid = GetCurrentProcessId ();

      memset (&te, 0, sizeof te);
      te.dwSize = sizeof te;
      if (Thread32First (snap, &te))
	do
	  {
	    if (te.th32OwnerProcessID == pid && te.th32ThreadID != self_tid
		&& dump_nthreads < DUMP_MAX_THREADS)
	      dump_tids[dump_nthreads++] = te.th32ThreadID;
	    te.dwSize = sizeof te;
	  }
	while (Thread32Next (snap, &te));
      CloseHandle (snap);
    }

  /* Suspend each thread in turn and record its stack.  */
  for (unsigned t = 0; t < dump_nthreads; t++)
    {
      HANDLE th = OpenThread (THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT
			      | THREAD_QUERY_LIMITED_INFORMATION, FALSE,
			      dump_tids[t]);
      if (!th)
	continue;
      if (SuspendThread (th) != (DWORD) -1)
	{
	  CONTEXT ctx;
	  memset (&ctx, 0, sizeof ctx);
	  ctx.ContextFlags = CONTEXT_FULL;
	  if (GetThreadContext (th, &ctx))
	    dump_nframes[t] = walk_stack (&ctx, dump_frames[t]);
	  ResumeThread (th);
	}
      CloseHandle (th);
    }

  /* Everything is running again: print.  */
  get_thread_description_fn get_desc = reinterpret_cast<get_thread_description_fn>
    (reinterpret_cast<void *>
     (GetProcAddress (GetModuleHandleW (L"kernel32.dll"),
		      "GetThreadDescription")));
  for (unsigned t = 0; t < dump_nthreads; t++)
    {
      PWSTR desc = NULL;
      if (get_desc)
	{
	  HANDLE th = OpenThread (THREAD_QUERY_LIMITED_INFORMATION, FALSE,
				  dump_tids[t]);
	  if (th)
	    {
	      if (FAILED (get_desc (th, &desc)))
		desc = NULL;
	      CloseHandle (th);
	    }
	}
      fprintf (stderr, "--- thread %lu name \"%ls\"%s%s\n",
	       (unsigned long) dump_tids[t], desc ? desc : L"",
	       dump_tids[t] == loader_tid ? " [loader]" : "",
	       spin_tid && dump_tids[t] == spin_tid ? " [spin]" : "");
      if (desc)
	LocalFree (desc);

      for (unsigned f = 0; f < dump_nframes[t]; f++)
	{
	  DWORD64 rip = dump_frames[t][f];
	  HMODULE hm = NULL;
	  WCHAR path[MAX_PATH];

	  if (GetModuleHandleExW (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
				  | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				  reinterpret_cast<LPCWSTR> (rip), &hm)
	      && hm && GetModuleFileNameW (hm, path, MAX_PATH))
	    {
	      const WCHAR *base = path;
	      for (const WCHAR *p = path; *p; p++)
		if (*p == L'\\' || *p == L'/')
		  base = p + 1;
	      fprintf (stderr, "  frame %02u %ls+0x%llx\n", f, base,
		       (unsigned long long) (rip - reinterpret_cast<DWORD64> (hm)));
	    }
	  else
	    fprintf (stderr, "  frame %02u ?+0x%llx\n", f,
		     (unsigned long long) rip);
	}
      fflush (stderr);
    }
  fprintf (stderr, "--- end of dump\n");
  fflush (stderr);

  Sleep (INFINITE);
  return 0;
}

static int
child (const char *mode, const char *dll)
{
  bool do_kill = false;
  bool do_pthread_kill = false;

  if (strcmp (mode, "alarm") == 0)
    alarm_mode = true;
  else if (strcmp (mode, "kill") == 0)
    do_kill = true;
  else if (strcmp (mode, "pthread_kill") == 0)
    do_pthread_kill = true;
  else
    {
      fprintf (stderr, "unknown mode %s\n", mode);
      return 2;
    }

  loader_tid = GetCurrentThreadId ();
  if (!CreateThread (NULL, 0, watchdog_thread, NULL, 0, NULL))
    fprintf (stderr, "warning: cannot start the watchdog: %lu\n",
	     (unsigned long) GetLastError ());

  HMODULE h = LoadLibraryA (dll);
  if (!h)
    {
      fprintf (stderr, "LoadLibrary (%s) failed: %lu\n", dll,
	       (unsigned long) GetLastError ());
      return 2;
    }

  init_fn dll_init = reinterpret_cast<init_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "msys_dll_init")));
  signal_fn sig = reinterpret_cast<signal_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "signal")));
  alrm = reinterpret_cast<alarm_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "alarm")));
  pthread_create_fn pt_create = reinterpret_cast<pthread_create_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "pthread_create")));
  kill_fn kill_p = reinterpret_cast<kill_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "kill")));
  getpid_fn getpid_p = reinterpret_cast<getpid_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "getpid")));
  pthread_kill_fn pt_kill = reinterpret_cast<pthread_kill_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "pthread_kill")));
  errno_fn errno_p = reinterpret_cast<errno_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "__errno")));
  sigpending_p = reinterpret_cast<sigpending_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "sigpending")));
  pthread_sigmask_p = reinterpret_cast<pthread_sigmask_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "pthread_sigmask")));
  getitimer_p = reinterpret_cast<getitimer_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "getitimer")));
  if (!dll_init || !sig || !alrm || !pt_create)
    {
      fprintf (stderr, "cannot find msys_dll_init, signal, alarm or "
			"pthread_create\n");
      return 2;
    }
  if ((do_kill && (!kill_p || !getpid_p || !errno_p))
      || (do_pthread_kill && (!pt_kill || !errno_p)))
    {
      fprintf (stderr, "cannot find kill, getpid, pthread_kill or __errno\n");
      return 2;
    }
  if (!sigpending_p || !pthread_sigmask_p || !getitimer_p)
    fprintf (stderr, "warning: sigpending, pthread_sigmask or getitimer "
		     "not found\n");

  /* Initialize Cygwin for this thread.  Once this has returned, the thread
     is no longer initialized and is not a target for signals.  */
  dll_init ();

  sig (SIGALRM_NUM, alarm_handler);

  void *thread = NULL;
  if (pt_create (&thread, NULL, spin_thread, NULL) != 0)
    {
      fprintf (stderr, "pthread_create failed\n");
      return 2;
    }

  if (do_kill || do_pthread_kill)
    {
      /* Wait until the pthread is running, give it time to enter its spin
	 loop, then send the signal from this thread.  */
      for (int i = 0; !spin_tid && i < 5000; i++)
	Sleep (1);
      Sleep (300);

      int r;
      if (do_kill)
	{
	  r = kill_p (getpid_p (), SIGALRM_NUM);
	  fprintf (stderr, "loader: kill returned %d errno %d\n", r,
		   *errno_p ());
	}
      else
	{
	  r = pt_kill (thread, SIGALRM_NUM);
	  fprintf (stderr, "loader: pthread_kill returned %d errno %d\n", r,
		   *errno_p ());
	}
      fflush (stderr);
    }

  /* Wait for the thread to publish its handle.  */
  for (int i = 0; !spin_handle && i < 5000; i++)
    Sleep (1);
  if (!spin_handle)
    {
      fprintf (stderr, "the pthread did not start\n");
      return 2;
    }

  /* Wait for the pthread to exit completely before the DLL is unmapped.
     Do not use pthread_join: the TLS of this thread has been removed.  */
  if (WaitForSingleObject (spin_handle, 30000) != WAIT_OBJECT_0)
    {
      fprintf (stderr, "the pthread did not finish within 30 seconds\n");
      return 2;
    }

  if (!got_signal)
    {
      fprintf (stderr, "SIGALRM was not delivered within 10 seconds\n");
      return SKIP;
    }
  if (handler_tid != spin_tid)
    {
      fprintf (stderr, "SIGALRM handler ran on another thread\n");
      return SKIP;
    }

  /* Let the signal and timer threads of the DLL go back to their kernel
     waits before their code is unmapped.  */
  Sleep (200);

  if (!FreeLibrary (h))
    {
      fprintf (stderr, "FreeLibrary failed: %lu\n",
	       (unsigned long) GetLastError ());
      return 3;
    }

  const char *base = strrchr (dll, '/');
  const char *bs = strrchr (dll, '\\');
  if (bs && (!base || bs > base))
    base = bs;
  base = base ? base + 1 : dll;
  if (GetModuleHandleA (base))
    {
      fprintf (stderr, "DLL still loaded after FreeLibrary\n");
      return 3;
    }

  /* On x86_64 a C++ throw is dispatched through RaiseException(), so every
     registered vectored exception handler is called first, and the exception
     is then resolved by unwinding.  A handler left behind by the DLL would
     crash here.  The exception must not be resumed with
     EXCEPTION_CONTINUE_EXECUTION: the DLL also registers a vectored continue
     handler at startup, and that one is a separate issue.  */
  try
    {
      do_throw ();
    }
  catch (int)
    {
    }

  exit (0);
}

/* Run the child in the given mode.  Return its exit code, or -1 on timeout
   and -2 if it could not be started.  */
static long
run_child (const char *exe, const char *mode, const char *dll)
{
  char cmd[2 * MAX_PATH + 64];

  fprintf (stderr, "=== mode %s ===\n", mode);
  fflush (stderr);
  snprintf (cmd, sizeof cmd, "\"%s\" child %s \"%s\"", exe, mode, dll);

  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  memset (&si, 0, sizeof si);
  si.cb = sizeof si;
  if (!CreateProcessA (exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
    {
      fprintf (stderr, "CreateProcess failed: %lu\n",
	       (unsigned long) GetLastError ());
      return -2;
    }

  if (WaitForSingleObject (pi.hProcess, 18000) != WAIT_OBJECT_0)
    {
      TerminateProcess (pi.hProcess, 1);
      fprintf (stderr, "=== mode %s: timeout ===\n", mode);
      fflush (stderr);
      CloseHandle (pi.hProcess);
      CloseHandle (pi.hThread);
      return -1;
    }

  DWORD ec = 1;
  GetExitCodeProcess (pi.hProcess, &ec);
  CloseHandle (pi.hProcess);
  CloseHandle (pi.hThread);

  fprintf (stderr, "=== mode %s: exit 0x%lx ===\n", mode, (unsigned long) ec);
  fflush (stderr);
  return (long) ec;
}

static int
parent (const char *dll)
{
  char exe[MAX_PATH];
  static const char *const modes[] = { "alarm", "kill", "pthread_kill" };

  if (!GetModuleFileNameA (NULL, exe, sizeof exe))
    {
      fprintf (stderr, "GetModuleFileName failed: %lu\n",
	       (unsigned long) GetLastError ());
      return 1;
    }

  bool fail = false;
  bool skip = false;
  for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; i++)
    {
      long ec = run_child (exe, modes[i], dll);
      if (ec == SKIP)
	skip = true;
      else if (ec != 0)
	fail = true;
    }

  if (fail)
    return 1;
  return skip ? SKIP : 0;
}

int
main (int argc, char **argv)
{
  if (argc >= 4 && strcmp (argv[1], "child") == 0)
    return child (argv[2], argv[3]);
  return parent (argc >= 2 ? argv[1] : "msys-2.0.dll");
}
