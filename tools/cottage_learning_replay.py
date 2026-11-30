#!/usr/bin/env python3
"""Decode a locally exported /api/mpc/replay file (ELR1).
One-step pre-update predictions are reproducible; full historical RLS
covariance and future forecast snapshots are not stored in this journal.
Never treats rejected or missing slots as accepted measurements.
"""
import argparse
import csv
import math
import struct
import sys
from pathlib import Path

RECORD = struct.Struct("<8I9q2Q22dQ")

def fingerprint(data):
    h = 14695981039346656037
    for b in data:
        h = ((h ^ b) * 1099511628211) & ((1 << 64) - 1)
    return h

def decode(raw):
    if len(raw) != RECORD.size or fingerprint(raw[:-8]) != int.from_bytes(raw[-8:], "little"):
        raise ValueError("Invalid record length or fingerprint")
    v = RECORD.unpack(raw)
    magic, version, identity, flags, before, after, reason, transitions = v[:8]
    if magic != 0x31524c45 or version != 1 or not identity or flags & ~16383 or transitions & ~65535:
        raise ValueError("Unsupported replay record")
    slot, room_a, room_b, req_a, req_b, weather, meter_a, meter_b, prev = v[8:17]
    if slot <= 0 or slot % 900:
        raise ValueError("Invalid slot")
    ti, tend, outdoor, kwh, target, transition, duty, uncertainty = v[19:27]
    theta = v[31:37]
    predicted = None
    if reason == 1:  # LearningObservation::Accepted
        heat = bool(flags & 8)
        prior = int(bool(flags & 4096)) if flags & 2048 else -1
        contiguous = prev > 0 and prev == slot - 900 and prior >= 0
        initial = prior if contiguous else int(bool(flags & 512))
        known = contiguous or bool(flags & 1024)
        fraction = duty if duty >= 0 else (float(heat) if transition < 0 else (1-transition if heat else transition))
        demand = min(1., max(0., target-ti)) if flags & 8192 else 1.
        u = fraction * demand if fraction > 0 else 0.
        starts = transitions & 255 if duty >= 0 else int(known and heat and initial == 0)
        stops = transitions >> 8 if duty >= 0 else int(known and not heat and initial == 1)
        phi = (ti-outdoor, u, u*outdoor, starts*demand, float(stops), 1.)
        predicted = outdoor + sum(a*b for a,b in zip(theta,phi))
        if not math.isfinite(predicted):
            raise ValueError("Nonfinite accepted prediction")
    return dict(identity=identity, slot_utc=slot, reason=reason, revision_before=before,
                revision_after=after, flags=flags, indoor_start_c=ti, measured_c=tend,
                predicted_c=predicted, error_c=None if predicted is None else predicted-tend,
                outdoor_c=outdoor, request_fraction=duty, transition_before_fraction=transition,
                timing_uncertainty=uncertainty, measured_kwh=kwh if flags & 32 else None,
                room_begin_utc=room_a, room_end_utc=room_b, request_begin_utc=req_a,
                request_end_utc=req_b, weather_fetched_utc=weather, meter_begin_utc=meter_a,
                meter_end_utc=meter_b)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    args = parser.parse_args()
    data = args.file.read_bytes()
    if not data or len(data) % RECORD.size:
        parser.error("Missing or incomplete replay")
    rows = [decode(data[i:i+RECORD.size]) for i in range(0,len(data),RECORD.size)]
    writer = csv.DictWriter(sys.stdout, fieldnames=list(rows[0]))
    writer.writeheader()
    writer.writerows(rows)

if __name__ == "__main__":
    main()
