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

   This program is built with MinGW and loads the DLL by itself, like cygload.
   The DLL path is its only argument.  It runs the test in a child process
   because cygrun turns a crash status such as 0xC0000005 into exit code 0,
   which automake counts as a pass.  The parent process never loads the DLL.
   It reads the real exit code of the child and passes it on.

   The test skips (exit code 77) when its precondition is not reached: the
   signal was not delivered to the spinning main thread within 10 seconds, or
   it was delivered on another thread.  In that case the handler was never
   registered and a clean exit means nothing. */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*handler_t) (int);
typedef handler_t (*signal_fn) (int, handler_t);
typedef unsigned (*alarm_fn) (unsigned);
typedef void (*init_fn) (void);

#define SIGALRM_NUM 14
#define SKIP 77

static volatile DWORD handler_tid;
static volatile int got_signal;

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

static void
do_throw ()
{
  throw 1;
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
  alarm_fn alrm = reinterpret_cast<alarm_fn>
    (reinterpret_cast<void *> (GetProcAddress (h, "alarm")));
  if (!dll_init || !sig || !alrm)
    {
      fprintf (stderr, "cannot find msys_dll_init, signal or alarm\n");
      return 2;
    }

  /* Initialize Cygwin for this thread.  */
  dll_init ();

  sig (SIGALRM_NUM, alarm_handler);

  DWORD main_tid = GetCurrentThreadId ();
  alrm (1);

  /* Spin in our own code, with no call into the DLL and no Windows call on
     every iteration.  A signal can only reach this thread through
     _cygtls::interrupt_now(), which single-steps it and registers the
     vectored exception handler.  */
  DWORD start = GetTickCount ();
  unsigned long n = 0;
  while (!got_signal)
    if ((++n & 0xfffff) == 0 && GetTickCount () - start > 10000)
      break;

  if (!got_signal)
    {
      fprintf (stderr, "SIGALRM was not delivered within 10 seconds\n");
      return SKIP;
    }
  if (handler_tid != main_tid)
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

  if (WaitForSingleObject (pi.hProcess, 30000) != WAIT_OBJECT_0)
    {
      fprintf (stderr, "child did not finish within 30 seconds\n");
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
