#!/usr/bin/env python3
"""Summarize a Room Monitor log over an explicitly recorded test window."""
import argparse
import json
import math
from datetime import datetime
from pathlib import Path

PERIOD_S = 30


def timestamp(value):
    result = datetime.fromisoformat(value.replace("Z", "+00:00"))
    if result.tzinfo is None:
        raise ValueError("Include a time zone or Z in each timestamp.")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("history", type=Path)
    parser.add_argument("start", type=timestamp, help="ISO 8601 time with offset")
    parser.add_argument("end", type=timestamp, help="ISO 8601 time with offset")
    args = parser.parse_args()
    duration = (args.end - args.start).total_seconds()
    if duration < PERIOD_S or duration % PERIOD_S:
        parser.error("Choose a positive test window in multiples of 30 seconds.")

    samples = {}
    malformed = duplicates = 0
    with args.history.open(encoding="utf-8") as history:
        for line in history:
            try:
                data = json.loads(line)
                received = timestamp(data["received_at"])
                if not args.start <= received < args.end:
                    continue
                key = (data["boot_id"], int(data["seq"]))
                if not isinstance(key[0], str) or key[1] < 1:
                    raise ValueError("Invalid boot ID or sequence.")
                if not math.isfinite(data["temp_c"]):
                    raise ValueError("Invalid temperature.")
                if key in samples:
                    duplicates += 1
                if key not in samples or received < samples[key]:
                    samples[key] = received
            except (KeyError, TypeError, ValueError, AttributeError):
                malformed += 1

    expected = int(duration / PERIOD_S)
    ordered = sorted((received, boot, seq) for (boot, seq), received in samples.items())
    print(f"Window: {args.start.isoformat()} to {args.end.isoformat()} (end excluded)")
    print(f"Duration: {duration / 3600:.3f} hours")
    print(f"Unique readings: {len(ordered)} / {expected} expected ({100 * len(ordered) / expected:.2f}%)")
    print(f"Duplicate records in window: {duplicates}; malformed records scanned: {malformed}")
    print(f"Distinct boot IDs: {len({boot for _, boot, _ in ordered})}")
    if len(ordered) > expected:
        print("Extra readings observed. Check for manual publishes or another board.")
    if not ordered:
        print("No telemetry in the test window.")
        return

    print(f"First reading: {ordered[0][0].isoformat()}; last reading: {ordered[-1][0].isoformat()}")
    previous_time, previous_boot, previous_seq = args.start, None, None
    for received, boot, seq in ordered:
        seconds = (received - previous_time).total_seconds()
        if seconds > PERIOD_S * 1.5:
            print(f"Receive gap: {seconds:.1f} s from {previous_time.isoformat()} to {received.isoformat()}")
        if previous_boot is not None and boot != previous_boot:
            print(f"Boot ID changed from {previous_boot} to {boot} at {received.isoformat()}")
        if boot == previous_boot and seq > previous_seq + 1:
            print(f"Missing sequence range on {boot}: {previous_seq + 1}–{seq - 1}")
        previous_time, previous_boot, previous_seq = received, boot, seq
    seconds = (args.end - previous_time).total_seconds()
    if seconds > PERIOD_S * 1.5:
        print(f"No readings in final {seconds:.1f} s of the window.")
    print("Use the outage notes to explain gaps. Receipt timestamps alone do not establish device uptime.")


if __name__ == "__main__":
    main()
