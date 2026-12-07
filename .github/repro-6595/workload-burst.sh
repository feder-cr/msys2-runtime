# SIGUSR1 burst workload: the main thread stays in shell code (pure arithmetic,
# no forks, no external commands) so that signals are delivered through
# _cygtls::interrupt_now.  Run it in a directory where "stop" and "pid" are
# created/read by the controller.
n=0
trap 'n=$((n+1))' USR1
echo $$ > pid
i=0; y=0
while :; do
  i=$((i+1))
  y=$((y+i*i))
  if [ $((i % 20000)) -eq 0 ]; then
    if [ -e stop ]; then break; fi
  fi
done
echo "DONE i=$i n=$n"
exit 0
