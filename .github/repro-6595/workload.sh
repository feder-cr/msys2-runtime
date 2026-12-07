# SIGCHLD storm: asynchronous children, substitutions and shell arithmetic.
i=0; y=0
while [ "$i" -lt "$N" ]; do
  true & true & true &
  x=$(true); rc=$?
  read a < <(echo 1); rc2=$?
  if [ "$rc" -ne 0 ] || [ "$rc2" -ne 0 ]; then echo "SUBFAIL i=$i rc=$rc rc2=$rc2" >&2; fi
  for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do y=$((y+k*k)); done
  x=$(true)
  i=$((i+1))
  if [ $((i % 20)) -eq 0 ]; then echo "$i" > progress; fi
done
wait
echo "$i" > progress
echo DONE
