/* Check that a signal survives a single step that is already in flight when
   interrupt_now() stops waiting for it.

   interrupt_now() sets TF in the context of the target, resumes it and waits
   10 ms for the exception handler to report the step.  The test hook (see
   singlestep-common.h) makes the handler arrive 50 ms late, after the step
   was taken and its exception is in dispatch, so the wait times out.  The
   exception must not be left without a handler: it would kill the process
   with STATUS_SINGLE_STEP.

   This file is part of Cygwin.

   This software is a copyrighted work licensed under the terms of the
   Cygwin license.  Please consult the file "CYGWIN_LICENSE" for details. */

#include "singlestep-common.h"

static void
scenario (int fd)
{
  pthread_t t;
  char val[32];

  if (!ss_start_target (&t))
    ss_report (fd, 0, "cannot start the target thread\n");

  pthread_kill (t, SIGUSR1);

  if (!ss_wait_env ("CYGWIN_TEST_SINGLESTEP_TIMEOUT", val, sizeof val)
      || !GetEnvironmentVariableA ("CYGWIN_TEST_SINGLESTEP_HOOK", NULL, 0))
    ss_report (fd, 0, "the hook or the timeout did not run\n");
  fprintf (stderr, "the hook and the timeout ran\n");

  if (!ss_wait_flag (&ss_signaled))
    ss_report (fd, 0, "the signal was not delivered\n");
  /* The late handler is done well within this.  */
  Sleep (300);
  pthread_join (t, NULL);
  ss_report (fd, 1, "survived the late single step, signal delivered\n");
}

int
main (int argc, char **argv)
{
  return ss_main (argc, argv, "singlestep-inflight", "inflight", scenario);
}
