#!/usr/bin/env python3
"""Run sample transcripts through the server's classifier (needs llama-server)."""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fire_server as fs  # noqa: E402

SAMPLES = [
    "Remind me to call the bank at 3 pm",
    "Remind me in 10 minutes to take the pizza out",
    "Remind me to water the plants tomorrow at 9",
    "Remind me to check the oven",
    "Buy milk and eggs on the way home",
    "I need to send the invoice to Marco",
    "Idea: the Fire could vibrate when a reminder is due",
    "The wifi password for the office is on the fridge",
]
now = time.time()
for s in SAMPLES:
    t = time.time()
    kind, title, due = fs.classify(s, now)
    when = time.strftime(" @ %a %H:%M", time.localtime(due)) if due else ""
    print("%-9s %-38s%s  (%.1fs)  <- %s" % (kind, title[:38], when, time.time() - t, s))
