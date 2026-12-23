#!/usr/bin/env bash
# Times the routes selfdispatch_ci.sql serves, and shows what an unquoted parameter in a shell route does.
for i in $(seq 60); do curl -sf localhost:8000/health > /dev/null && break; sleep 1; done
for r in plain sh py; do
  start=$(date +%s%N)
  for i in $(seq 50); do curl -sf localhost:8000/$r > /dev/null; done
  echo "$r: $(( ($(date +%s%N) - start) / 50000000 )) ms per request"
done
echo "inj with a plain name:"; curl -s 'localhost:8000/inj?name=world'; echo
echo "inj with name=x; id :"; curl -s --get --data-urlencode 'name=x; id' localhost:8000/inj; echo
