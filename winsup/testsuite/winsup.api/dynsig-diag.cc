/* dynsig-diag.cc

   Fork-only diagnostic.  Not a test, not meant for upstream, and not part
   of any TESTS list.

   Question answered: when a MinGW program loads msys-2.0.dll dynamically
   (LoadLibrary followed by msys_dll_init, as winsup.api/cygload.cc does),
   does the Cygwin signal thread (the cygthread named "sig", created in
   sigproc_init as `new cygthread (wait_sig, cygself, "sig")`) ever exist?
   If it does, when does it exit and with what exit code?

   How: a plain Win32 watchdog thread, started before LoadLibrary, never
   calls anything in the DLL.  Every millisecond it takes a thread snapshot
   of this process.  Each new thread id is opened at once (the handle is
   kept for the rest of the run, so the exit code survives the thread) and
   its Win32 start address and thread description are recorded.  At 0, 200,
   1000 and 3000 ms after msys_dll_init returned, the watchdog prints every
   thread it has seen: name, start address (module + offset), first-seen
   time, alive or gone and the exit code.  The loading thread calls
   sigpending() at 1500 ms; the watchdog reports at 3000 ms whether that
   call returned.  Then the watchdog ends the process with TerminateProcess,
   so a blocked loader cannot hang the run.

   While polling, the watchdog does not call anything that takes the loader
   lock (no GetModuleHandleEx, GetModuleFileName or LoadLibrary), because
   the loading thread holds that lock inside LoadLibrary.  Module names are
   resolved only when a block is printed, which is after LoadLibrary
   returned.

   Two modes.  "control" (the default) leaves the loading thread alone until
   sigpending.  "alertable" makes the loading thread call SleepEx (100, TRUE)
   right after msys_dll_init returned, so that queued user APCs can run on it;
   the watchdog reports the SleepEx return value in the t0+200 ms block.

   Usage: dynsig-diag [path-to-msys-2.0.dll [control|alertable]]
   (defaults "msys-2.0.dll" and "control")

   Exit status: 0 when the report was printed (the process is ended by the
   watchdog), 2 when the mode is unknown or the DLL could not be loaded or
   initialized, 3 when msys_dll_init never returned.  */

#ifndef __USE_MINGW_ANSI_STDIO
#define __USE_MINGW_ANSI_STDIO 1
#endif

#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

typedef LONG (NTAPI *NtQueryInformationThread_t) (HANDLE, ULONG, PVOID, ULONG,
						  PULONG);
typedef LONG (NTAPI *NtSetTimerResolution_t) (ULONG, BOOLEAN, PULONG);
typedef HRESULT (WINAPI *GetThreadDescription_t) (HANDLE, PWSTR *);

#define ThreadQuerySetWin32StartAddress 9
#define MAX_THREADS 256
#define NAME_LEN 64
#define NO_T0_TIMEOUT_MS 60000

struct thread_info
{
  DWORD tid;
  HANDLE handle;		/* NULL if OpenThread failed */
  LONGLONG first_seen;		/* QPC counts */
  PVOID start;			/* Win32 start address, 0 until known */
  char name[NAME_LEN * 4];	/* last non-empty thread description */
};

static thread_info threads[MAX_THREADS];
static int nthreads;
static int ignored_threads;	/* seen while the table was full */

static NtQueryInformationThread_t pNtQueryInformationThread;
static GetThreadDescription_t pGetThreadDescription;

static LONGLONG qpc_freq;
static DWORD pid;
static DWORD loader_tid;
static DWORD watchdog_tid;

/* Set by the loading thread right after msys_dll_init returns.  */
static HANDLE t0_event;
static volatile LONGLONG t0_qpc;

/* sigpending state, written by the loading thread, read by the watchdog.
   sp_state: 0 not started, 1 inside the call, 2 returned, 3 not found.  */
static volatile LONGLONG sp_start_qpc;
static volatile LONGLONG sp_end_qpc;
static volatile int sp_rv;
static volatile int sp_state;

/* Mode, set in main before the watchdog starts.  */
static bool alertable_mode;

/* SleepEx state (alertable mode only), written by the loading thread, read
   by the watchdog.  sleepex_state: 0 not called, 1 inside the call,
   2 returned.  */
static volatile DWORD sleepex_rv;
static volatile int sleepex_state;

static const int report_ms[] = { 0, 200, 1000, 3000 };

static CRITICAL_SECTION out_lock;

/* All output goes through here: stdout, flushed after every line.  */
static void
out (const char *fmt, ...)
{
  va_list ap;

  EnterCriticalSection (&out_lock);
  va_start (ap, fmt);
  vprintf (fmt, ap);
  va_end (ap);
  fflush (stdout);
  LeaveCriticalSection (&out_lock);
}

static LONGLONG
qpc_now ()
{
  LARGE_INTEGER li;
  QueryPerformanceCounter (&li);
  return li.QuadPart;
}

/* Milliseconds from QPC counts "base" to "t"; negative if t is earlier.  */
static long
ms_between (LONGLONG base, LONGLONG t)
{
  return (long) (((t - base) * 1000) / qpc_freq);
}

/* Sleep until "ms" milliseconds after QPC count "base".  */
static void
sleep_until (LONGLONG base, long ms)
{
  for (;;)
    {
      long left = ms - ms_between (base, qpc_now ());
      if (left <= 0)
	return;
      Sleep (left);
    }
}

/* Module base name and offset of an address.  Takes the loader lock, so
   only call it when no thread can be stuck inside LoadLibrary.  */
static void
format_addr (PVOID addr, bool resolve, char *buf, size_t n)
{
  HMODULE mod = NULL;
  char path[MAX_PATH];

  if (resolve && addr
      && GetModuleHandleExW (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
			     | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			     (LPCWSTR) addr, &mod)
      && GetModuleFileNameA (mod, path, sizeof path))
    {
      const char *base = path;
      for (const char *p = path; *p; p++)
	if (*p == '\\' || *p == '/')
	  base = p + 1;
      snprintf (buf, n, "%s+0x%lx", base,
		(unsigned long) ((char *) addr - (char *) mod));
    }
  else
    snprintf (buf, n, "?+0x%llx", (unsigned long long) (ULONG_PTR) addr);
}

static void
update_start (thread_info *t)
{
  PVOID addr = NULL;

  if (t->start || !t->handle || !pNtQueryInformationThread)
    return;
  if (pNtQueryInformationThread (t->handle, ThreadQuerySetWin32StartAddress,
				 &addr, sizeof addr, NULL) >= 0)
    t->start = addr;
}

static void
update_name (thread_info *t)
{
  PWSTR w = NULL;
  char buf[NAME_LEN * 4];
  int len, n;

  if (!t->handle || !pGetThreadDescription)
    return;
  if (FAILED (pGetThreadDescription (t->handle, &w)) || !w)
    return;
  len = (int) wcslen (w);
  if (len > NAME_LEN - 1)
    len = NAME_LEN - 1;
  if (len > 0)
    {
      n = WideCharToMultiByte (CP_UTF8, 0, w, len, buf, sizeof buf - 1,
			       NULL, NULL);
      if (n > 0)
	{
	  buf[n] = '\0';
	  memcpy (t->name, buf, n + 1);
	}
    }
  LocalFree (w);
}

static bool
is_gone (thread_info *t)
{
  return !t->handle || WaitForSingleObject (t->handle, 0) == WAIT_OBJECT_0;
}

/* One poll: find new threads of this process and refresh the ones alive.  */
static void
poll_threads ()
{
  HANDLE snap = CreateToolhelp32Snapshot (TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE)
    return;

  /* Time the snapshot was in hand: a new thread existed by then.  */
  LONGLONG now = qpc_now ();
  THREADENTRY32 te;
  te.dwSize = sizeof te;
  if (Thread32First (snap, &te))
    do
      {
	if (te.th32OwnerProcessID == pid)
	  {
	    int i;
	    for (i = 0; i < nthreads; i++)
	      if (threads[i].tid == te.th32ThreadID)
		break;
	    if (i == nthreads)
	      {
		if (nthreads >= MAX_THREADS)
		  ignored_threads++;
		else
		  {
		    thread_info *t = &threads[nthreads++];
		    memset (t, 0, sizeof *t);
		    t->tid = te.th32ThreadID;
		    t->first_seen = now;
		    t->handle = OpenThread (THREAD_QUERY_INFORMATION
					    | SYNCHRONIZE, FALSE, t->tid);
		  }
	      }
	  }
	te.dwSize = sizeof te;
      }
    while (Thread32Next (snap, &te));
  CloseHandle (snap);

  for (int i = 0; i < nthreads; i++)
    if (!is_gone (&threads[i]))
      {
	update_start (&threads[i]);
	update_name (&threads[i]);
      }
}

static void
print_block (long ms, LONGLONG base, bool resolve)
{
  out ("=== t=%ld ms ===\n", ms);
  for (int i = 0; i < nthreads; i++)
    {
      thread_info *t = &threads[i];
      char where[MAX_PATH + 32];
      char state[48];

      update_start (t);
      format_addr (t->start, resolve, where, sizeof where);
      if (!t->handle)
	snprintf (state, sizeof state, "gone exit unknown");
      else if (is_gone (t))
	{
	  DWORD code = 0;
	  GetExitCodeThread (t->handle, &code);
	  snprintf (state, sizeof state, "gone exit 0x%lx",
		    (unsigned long) code);
	}
      else
	snprintf (state, sizeof state, "alive");
      out ("tid %lu name \"%s\" start %s first_seen %ld %s%s%s\n",
	   (unsigned long) t->tid, t->name, where,
	   ms_between (base, t->first_seen), state,
	   t->tid == loader_tid ? " [loader]" : "",
	   t->tid == watchdog_tid ? " [watchdog]" : "");
    }
  if (ignored_threads)
    out ("(thread table full: %d thread(s) not tracked)\n", ignored_threads);
}

static DWORD WINAPI
watchdog (void *)
{
  LONGLONG start = qpc_now ();
  int next = 0;

  watchdog_tid = GetCurrentThreadId ();

  out ("mode: %s\n", alertable_mode ? "alertable" : "control");

  for (;;)
    {
      poll_threads ();

      if (WaitForSingleObject (t0_event, 0) != WAIT_OBJECT_0)
	{
	  if (ms_between (start, qpc_now ()) > NO_T0_TIMEOUT_MS)
	    {
	      /* msys_dll_init never returned; the loader may still hold the
		 loader lock, so do not resolve module names here.  */
	      out ("timeout: msys_dll_init did not return\n");
	      print_block (ms_between (start, qpc_now ()), start, false);
	      out ("=== end ===\n");
	      TerminateProcess (GetCurrentProcess (), 3);
	    }
	  Sleep (1);
	  continue;
	}

      LONGLONG t0 = t0_qpc;
      while (next < 4 && ms_between (t0, qpc_now ()) >= report_ms[next])
	{
	  long ms = ms_between (t0, qpc_now ());
	  print_block (ms, t0, true);
	  if (alertable_mode && report_ms[next] == 200)
	    {
	      if (sleepex_state == 2)
		out ("SleepEx returned %lu\n", (unsigned long) sleepex_rv);
	      else
		out ("SleepEx not returned yet\n");
	    }
	  if (report_ms[next] == 3000)
	    {
	      if (sp_state == 2)
		out ("sigpending: returned %d after %ld ms\n", (int) sp_rv,
		     ms_between (sp_start_qpc, sp_end_qpc));
	      else if (sp_state == 3)
		out ("sigpending: not found in the DLL\n");
	      else if (sp_state == 1)
		out ("sigpending: still blocked after %ld ms\n",
		     ms_between (sp_start_qpc, qpc_now ()));
	      else
		out ("sigpending: not called\n");
	    }
	  next++;
	}
      if (next >= 4)
	{
	  out ("=== end ===\n");
	  fflush (stdout);
	  TerminateProcess (GetCurrentProcess (), 0);
	}
      Sleep (1);
    }
  return 0;
}

int
main (int argc, char **argv)
{
  const char *dll = argc > 1 ? argv[1] : "msys-2.0.dll";
  const char *mode = argc > 2 ? argv[2] : "control";
  HMODULE kernel32 = GetModuleHandleA ("kernel32.dll");
  HMODULE ntdll = GetModuleHandleA ("ntdll.dll");

  InitializeCriticalSection (&out_lock);
  if (!strcmp (mode, "alertable"))
    alertable_mode = true;
  else if (strcmp (mode, "control"))
    {
      out ("unknown mode \"%s\" (control or alertable)\n", mode);
      return 2;
    }
  QueryPerformanceFrequency ((LARGE_INTEGER *) &qpc_freq);
  pid = GetCurrentProcessId ();
  loader_tid = GetCurrentThreadId ();

  pNtQueryInformationThread = (NtQueryInformationThread_t)
    GetProcAddress (ntdll, "NtQueryInformationThread");
  pGetThreadDescription = (GetThreadDescription_t)
    GetProcAddress (kernel32, "GetThreadDescription");

  /* Ask for a 1 ms timer resolution so that Sleep (1) polls every ~1 ms.  */
  NtSetTimerResolution_t set_res = (NtSetTimerResolution_t)
    GetProcAddress (ntdll, "NtSetTimerResolution");
  if (set_res)
    {
      ULONG cur;
      set_res (10000, TRUE, &cur);
    }

  t0_event = CreateEventA (NULL, TRUE, FALSE, NULL);
  if (!CreateThread (NULL, 0, watchdog, NULL, 0, NULL))
    {
      out ("CreateThread failed: %lu\n", (unsigned long) GetLastError ());
      return 2;
    }

  HMODULE lib = LoadLibraryA (dll);
  if (!lib)
    {
      out ("LoadLibrary failed: %lu\n", (unsigned long) GetLastError ());
      TerminateProcess (GetCurrentProcess (), 2);
    }

  void (*cyginit) () = (void (*) ()) GetProcAddress (lib, "msys_dll_init");
  if (!cyginit)
    {
      out ("msys_dll_init not found\n");
      TerminateProcess (GetCurrentProcess (), 2);
    }
  cyginit ();

  t0_qpc = qpc_now ();
  SetEvent (t0_event);

  if (alertable_mode)
    {
      sleepex_state = 1;
      sleepex_rv = SleepEx (100, TRUE);
      sleepex_state = 2;
    }

  sleep_until (t0_qpc, 1500);

  int (*sigpend) (void *) = (int (*) (void *)) GetProcAddress (lib,
							       "sigpending");
  if (!sigpend)
    sp_state = 3;
  else
    {
      char set[16];
      memset (set, 0, sizeof set);
      sp_start_qpc = qpc_now ();
      sp_state = 1;
      int rv = sigpend (set);
      sp_end_qpc = qpc_now ();
      sp_rv = rv;
      sp_state = 2;
    }

  /* The watchdog ends the process at t0 + 3000 ms.  */
  Sleep (INFINITE);
  return 0;
}

extern "C" int mainCRTStartup ();

/* Same idea as cygloadCRTStartup in cygload.cc: msys_dll_init overwrites the
   top of the main thread's stack with the Cygwin thread data, so reserve
   space between that area and the frames of main.  cygload backs up and
   restores the bytes in between because it returns; this program never
   returns (the watchdog ends the process), so there is nothing to restore.  */
extern "C" int __stdcall
dynsig_diag_CRTStartup ()
{
  volatile char padding[32768];

  padding[0] = 0;
  int ret = mainCRTStartup ();
  padding[sizeof padding - 1] = 0;
  return ret;
}
