#!/usr/bin/env python3
# (C) Copyright 2026 Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run CPU/GPU native CaRT interop on one configured Linux RDMA node."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import time


def run_case(binary, cpu_binary, server_mode, client_mode, args):
    env = os.environ.copy()
    env.update(D_PROVIDER="doca+rc", D_INTERFACE=args.interface,
               D_PORT=str(args.port), CRT_NATIVE_GPU_DEVICE=str(args.gpu),
               CRT_NATIVE_STATS="1")
    prefix = args.logs / f"{server_mode}-server-{client_mode}-client"
    with Path(str(prefix) + "-server.log").open("w") as output:
        server_binary = cpu_binary if server_mode == "cpu" else binary
        client_binary = cpu_binary if client_mode == "cpu" else binary
        server = subprocess.Popen([server_binary, "server"], stdout=output,
                                  stderr=subprocess.STDOUT,
                                  env={**env, "CRT_NATIVE_EXECUTION": server_mode})
        try:
            deadline = time.monotonic() + args.timeout
            uri = None
            while time.monotonic() < deadline:
                text = Path(str(prefix) + "-server.log").read_text()
                match = re.search(r"Server URI: (doca\+rc://[^\s]+)", text)
                if match:
                    uri = match[1]
                    break
                if server.poll() is not None:
                    raise RuntimeError(f"server exited; see {prefix}-server.log")
                time.sleep(0.1)
            if not uri:
                raise TimeoutError(f"server startup timed out; see {prefix}-server.log")
            with Path(str(prefix) + "-client.log").open("w") as client_output:
                subprocess.run([client_binary, "client", uri], stdout=client_output,
                               stderr=subprocess.STDOUT, check=True,
                               timeout=args.timeout,
                               env={**env, "CRT_NATIVE_EXECUTION": client_mode})
        finally:
            server.terminate()
            try:
                server.wait(timeout=30)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
                raise RuntimeError(f"server teardown timed out; see {prefix}-server.log")
        if server.returncode:
            raise RuntimeError(f"server exited {server.returncode}; see {prefix}-server.log")
    gpu_role = "server" if server_mode == "gpu" else "client"
    gpu_log = Path(str(prefix) + f"-{gpu_role}.log").read_text()
    counters = re.findall(r"doca\+rc GPU stats: send=(\d+) recv=(\d+) read=(\d+) write=(\d+)", gpu_log)
    totals = [sum(int(row[i]) for row in counters) for i in range(4)]
    if not totals[0] or not totals[1]:
        raise RuntimeError(f"GPU SEND/RECV not observed; see {prefix}-{gpu_role}.log")
    if gpu_role == "server" and (not totals[2] or not totals[3]):
        raise RuntimeError(f"GPU READ/WRITE not observed; see {prefix}-server.log")
    print(f"PASS: {client_mode} client -> {server_mode} server ({prefix}*.log)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=Path("install/bin/native_cart_smoke"))
    parser.add_argument("--cpu-binary", type=Path, help="optional older CPU smoke binary")
    parser.add_argument("--interface", required=True)
    parser.add_argument("--gpu", type=int, default=0)
    parser.add_argument("--port", type=int, default=31416)
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--logs", type=Path, default=Path("/tmp/cart-gpunetio-smoke"))
    args = parser.parse_args()
    if args.timeout <= 0 or args.gpu < 0 or not 1 <= args.port <= 65535:
        parser.error("timeout must be positive, GPU nonnegative, and port within 1..65535")
    binary = str(args.binary.resolve(strict=True))
    cpu_binary = str(args.cpu_binary.resolve(strict=True)) if args.cpu_binary else binary
    args.logs.mkdir(parents=True, exist_ok=True)
    run_case(binary, cpu_binary, "cpu", "gpu", args)
    run_case(binary, cpu_binary, "gpu", "cpu", args)


if __name__ == "__main__":
    main()
