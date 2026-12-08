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
   registered and a clean exit means nothing. */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*handler_t) (int);
typedef handler_t (*signal_fn) (int, handler_t);
typedef unsigned (*alarm_fn) (unsigned);
typedef void (*init_fn) (void);
typedef int (*pthread_create_fn) (void **, const void *, void *(*) (void *),
				  void *);

#define SIGALRM_NUM 14
#define SKIP 77

static volatile DWORD handler_tid;
static volatile int got_signal;
static volatile DWORD spin_tid;
static volatile HANDLE spin_handle;
static alarm_fn alrm;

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

  alrm (1);

  /* Spin with no call into the DLL and no Windows call on every iteration.  */
  DWORD start = GetTickCount ();
  unsigned long n = 0;
  while (!got_signal)
    if ((++n & 0xfffff) == 0 && GetTickCount () - start > 10000)
      break;

  return NULL;
}

static int
child (const char *dll)
{
  HMODULE h = LoadLibraryA (dll);
  if (!h)
    {
      fprintf (stderr, "LoadLibrary (%s) failed: %lu\n", dll, GetLastError ());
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
  if (!dll_init || !sig || !alrm || !pt_create)
    {
      fprintf (stderr, "cannot find msys_dll_init, signal, alarm or "
			"pthread_create\n");
      return 2;
    }

  /* Initialize Cygwin for this thread.  Once this has returned, the thread
     is no longer initialized and is not a target for signals.  */
  dll_init ();

  sig (SIGALRM_NUM, alarm_handler);

  void *thread;
  if (pt_create (&thread, NULL, spin_thread, NULL) != 0)
    {
      fprintf (stderr, "pthread_create failed\n");
      return 2;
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
      fprintf (stderr, "FreeLibrary failed: %lu\n", GetLastError ());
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

static int
parent (const char *dll)
{
  char exe[MAX_PATH];
  char cmd[2 * MAX_PATH + 32];

  if (!GetModuleFileNameA (NULL, exe, sizeof exe))
    {
      fprintf (stderr, "GetModuleFileName failed: %lu\n", GetLastError ());
      return 1;
    }
  snprintf (cmd, sizeof cmd, "\"%s\" child \"%s\"", exe, dll);

  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  memset (&si, 0, sizeof si);
  si.cb = sizeof si;
  if (!CreateProcessA (exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
    {
      fprintf (stderr, "CreateProcess failed: %lu\n", GetLastError ());
      return 1;
    }

  if (WaitForSingleObject (pi.hProcess, 60000) != WAIT_OBJECT_0)
    {
      fprintf (stderr, "child did not finish within 60 seconds\n");
      TerminateProcess (pi.hProcess, 1);
      return 1;
    }

  DWORD ec = 1;
  GetExitCodeProcess (pi.hProcess, &ec);
  CloseHandle (pi.hProcess);
  CloseHandle (pi.hThread);

  if (ec == 0)
    return 0;
  if (ec == SKIP)
    {
      fprintf (stderr, "SKIP: precondition not reached (see child message)\n");
      return SKIP;
    }
  fprintf (stderr, "FAIL: child exit code 0x%lx\n", (unsigned long) ec);
  return 1;
}

int
main (int argc, char **argv)
{
  if (argc >= 3 && strcmp (argv[1], "child") == 0)
    return child (argv[2]);
  return parent (argc >= 2 ? argv[1] : "msys-2.0.dll");
}
