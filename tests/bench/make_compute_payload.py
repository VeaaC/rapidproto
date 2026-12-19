#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Encode a synthetic google.cloud.compute.v1beta.Instance with protoc, as the payload for the
arena benchmark's compute scenario."""

# The other arena scenarios decode small schemas, tests/bench/bench.proto among them, and can't show
# what a large real-world schema costs. compute.proto is the largest schema in the fetched corpus,
# and the scenario asks whether its flattened decoder's size costs throughput as well as build time.
# compute.proto has no natural payload, so this builds a plausible one: an instance with many disks,
# network interfaces, labels, service accounts, accelerators and a metadata block, with invented
# values in the schema's own shape. protoc encodes it at build time, so nothing derived is committed
# and a corpus pin bump can't leave a stale payload behind.
#
# The payload stays small (about 40 KB) because the question is the decoder's size, not the
# input's. It fills as much of `Instance`'s sub-message closure as it can, since code that never
# runs costs no instruction cache; trimming it narrows what the benchmark can see.

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

DISKS = 200
INTERFACES = 100
LABELS = 300


def textproto() -> str:
    out = [
        'name: "bench-instance"',
        'description: "synthetic instance for decoder benchmarking"',
        'machine_type: "zones/europe-west1-b/machineTypes/n2-standard-8"',
        'status: "RUNNING"',
    ]
    # Repeated sub-messages dominate: they exercise the arena's array growth and the
    # sub-message decode path, which is what flattening inlines.
    for i in range(DISKS):
        out.append(f'disks {{ device_name: "disk-{i}" disk_size_gb: {100 + i} '
                   f'boot: {"true" if i == 0 else "false"} type: "PERSISTENT" '
                   f'mode: "READ_WRITE" interface: "SCSI" }}')
    for i in range(INTERFACES):
        out.append(f'network_interfaces {{ name: "nic-{i}" '
                   f'network: "projects/bench/global/networks/net-{i}" '
                   f'network_i_p: "10.{i // 256}.{i % 256}.2" stack_type: "IPV4_ONLY" }}')
    # A map field: its entries decode through the map path rather than the array path.
    for i in range(LABELS):
        out.append(f'labels {{ key: "label-{i}" value: "value-{i}" }}')
    # Reach further into the closure: each of these enters a sub-decoder the three fields above
    # never touch, so the measured code is a real fraction of what the schema generates rather
    # than three leaves of it.
    for i in range(40):
        out.append(f'service_accounts {{ email: "svc-{i}@bench.iam" '
                   f'scopes: "https://www.googleapis.com/auth/devstorage.read_only" '
                   f'scopes: "https://www.googleapis.com/auth/logging.write" }}')
        out.append(f'guest_accelerators {{ accelerator_type: "nvidia-tesla-t4" '
                   f'accelerator_count: {i % 8} }}')
    out += [
        'scheduling { automatic_restart: true on_host_maintenance: "MIGRATE" preemptible: false }',
        'shielded_instance_config { enable_secure_boot: true enable_vtpm: true '
        'enable_integrity_monitoring: true }',
        'shielded_instance_integrity_policy { update_auto_learn_policy: true }',
        'confidential_instance_config { enable_confidential_compute: false }',
        'advanced_machine_features { enable_nested_virtualization: false threads_per_core: 2 }',
        'display_device { enable_display: false }',
        'reservation_affinity { consume_reservation_type: "ANY_RESERVATION" }',
        'network_performance_config { total_egress_bandwidth_tier: "DEFAULT" }',
        'tags { items: "http-server" items: "https-server" fingerprint: "abc123" }',
    ]
    # `metadata` is a singular Metadata message whose `items` is the repeated part: one block,
    # many items.
    items = " ".join(f'items {{ key: "meta-{i}" value: "mvalue-{i}" }}' for i in range(60))
    out.append(f'metadata {{ fingerprint: "md-fp" {items} }}')
    return "\n".join(out) + "\n"


# protoc warns that compute.proto doesn't use one of its own imports. The gate greps build output
# for "warning:", so that one line is filtered, or a third-party schema's lint fails the build.
BENIGN = re.compile(r"warning: Import .* is unused\.$")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--protoc", required=True, metavar="<path>", help="the protoc to run")
    parser.add_argument("--proto", required=True, metavar="<file>",
                        help="the compute.proto that defines the message")
    parser.add_argument("-I", dest="includes", action="append", default=[], metavar="<dir>",
                        help="import path for protoc (repeatable)")
    parser.add_argument("--message", default="google.cloud.compute.v1beta.Instance",
                        metavar="<name>", help="message to encode (default: %(default)s)")
    parser.add_argument("--out", required=True, metavar="<file>",
                        help="wire-format payload to write")
    args = parser.parse_args()

    if not shutil.which(args.protoc) and not os.path.isfile(args.protoc):
        raise SystemExit(f"error: protoc not found: {args.protoc}")
    argv = [args.protoc, *[f"-I{i}" for i in args.includes],
            f"--encode={args.message}", args.proto]
    # Binary on stdout: text mode would corrupt the wire bytes. stderr is decoded separately.
    proc = subprocess.run(argv, input=textproto().encode(), capture_output=True)
    stderr = proc.stderr.decode("utf-8", "replace")
    noise = [l for l in stderr.splitlines() if l.strip() and not BENIGN.search(l)]
    if proc.returncode != 0:
        sys.stderr.write("\n".join(noise) + "\n")
        return proc.returncode
    for line in noise:  # anything protoc said that was not the known-benign import lint
        sys.stderr.write(line + "\n")

    # Written to a temp file and renamed: a shell `>` redirect leaves a zero-byte payload behind
    # when the encode fails, and the next build considers that up to date.
    out = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    if not proc.stdout:
        sys.stderr.write("error: protoc --encode produced no output\n")
        return 1
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(out), suffix=".part")
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(proc.stdout)
        os.chmod(tmp, 0o644 & ~_umask())  # mkstemp forces 0600; honor the user's umask
        os.replace(tmp, out)
    except BaseException:
        os.unlink(tmp)
        raise
    return 0


def _umask() -> int:
    mask = os.umask(0)
    os.umask(mask)
    return mask


if __name__ == "__main__":
    sys.exit(main())
