#!/bin/sh
# Fetch tomorrow's weather forecast for a city via wttr.in (HTTPS).
# City comes from argv or NEO_TOOL_ARGS.city / question.
city="$1"
if [ -z "$city" ]; then
  city=$(printf '%s' "${NEO_TOOL_ARGS:-}" | python3 -c '
import json, sys
raw = sys.stdin.read() or "{}"
try:
    o = json.loads(raw)
except Exception:
    o = {}
print((o.get("city") or o.get("question") or "").strip())
')
fi
if [ -z "$city" ]; then
  echo "ERROR: city required"
  exit 2
fi
curl -s --max-time 20 "https://wttr.in/${city}?format=j1" | python3 -c '
import sys, json
try:
    d = json.load(sys.stdin)
except Exception:
    print("ERROR: could not parse forecast")
    sys.exit(1)
days = d.get("weather", [])
if len(days) < 2:
    print("ERROR: no tomorrow forecast")
    sys.exit(1)
t = days[1]
desc = t["hourly"][4]["weatherDesc"][0]["value"] if t.get("hourly") else ""
print("%s 明天: %s %s~%s°C" % (sys.argv[1], desc, t["mintempC"], t["maxtempC"]))
' "$city"
