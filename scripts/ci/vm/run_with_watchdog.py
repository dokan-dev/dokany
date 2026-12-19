#!/usr/bin/env python3
"""Streams a child command's combined output while enforcing wall-clock and idle watchdogs.

Shared by scripts/ci/vm/run_vm_tests.sh and scripts/ci/vm/run_vm_bench.sh to guard
guest SSH invocations against hung VMs. Exits with code 124 on either timeout and
mirrors the child's exit code (or 128 + signal) otherwise.
"""

from __future__ import annotations

import argparse
import os
import select
import subprocess
import sys
import time


def parse_args(argv: list[str]) -> argparse.Namespace:
  """Parses CLI flags and the child command following `--`."""
  parser = argparse.ArgumentParser(
      description=(
          'Run a command while streaming output and enforcing overall and idle'
          ' timeouts.'
      ),
  )
  parser.add_argument(
      '--overall-timeout',
      type=int,
      required=True,
      help='Maximum total wall-clock runtime in seconds (must be > 0).',
  )
  parser.add_argument(
      '--idle-timeout',
      type=int,
      default=0,
      help='Maximum silence between output bytes in seconds (0 disables).',
  )
  parser.add_argument(
      '--reason-file',
      default=None,
      help='Optional path where the timeout trigger reason is written.',
  )
  parser.add_argument(
      '--timeout-prefix',
      default=None,
      help='Optional stderr message prefix printed when a timeout occurs.',
  )
  parser.add_argument(
      'command',
      nargs=argparse.REMAINDER,
      help='Command to execute (preceded by `--`).',
  )
  args = parser.parse_args(argv)
  cmd = list(args.command)
  if cmd and cmd[0] == '--':
    cmd = cmd[1:]
  if not cmd:
    parser.error('a command is required after `--`')
  if args.overall_timeout <= 0:
    parser.error('--overall-timeout must be > 0')
  if args.idle_timeout < 0:
    parser.error('--idle-timeout must be >= 0')
  args.command = cmd
  return args


def run_with_watchdog(
    cmd: list[str],
    overall_timeout: int,
    idle_timeout: int,
    reason_file: str | None = None,
    timeout_prefix: str | None = None,
) -> int:
  """Executes `cmd`, streaming combined stdout/stderr until exit or timeout."""
  proc = subprocess.Popen(
      cmd,
      stdin=subprocess.DEVNULL,
      stdout=subprocess.PIPE,
      stderr=subprocess.STDOUT,
  )
  assert proc.stdout is not None
  fd = proc.stdout.fileno()
  start = time.monotonic()
  last_output = start
  timed_out_reason: str | None = None

  try:
    while True:
      now = time.monotonic()
      elapsed = now - start
      idle = now - last_output
      if elapsed >= overall_timeout:
        timed_out_reason = f'overall timeout ({overall_timeout}s)'
        break
      if idle_timeout > 0 and idle >= idle_timeout:
        timed_out_reason = (
            f'idle timeout ({idle_timeout}s without guest output)'
        )
        break

      remaining = overall_timeout - elapsed
      if idle_timeout > 0:
        remaining = min(remaining, idle_timeout - idle)
      wait_sec = min(1.0, max(0.05, remaining))

      readable, _, _ = select.select([fd], [], [], wait_sec)
      if readable:
        chunk = os.read(fd, 4096)
        if not chunk:
          break
        sys.stdout.buffer.write(chunk)
        sys.stdout.buffer.flush()
        last_output = time.monotonic()
      elif proc.poll() is not None:
        while True:
          chunk = os.read(fd, 4096)
          if not chunk:
            break
          sys.stdout.buffer.write(chunk)
          sys.stdout.buffer.flush()
        break

    if timed_out_reason is None:
      now = time.monotonic()
      wait_limit = max(0.0, overall_timeout - (now - start))
      limit_reason = f'overall timeout ({overall_timeout}s)'
      if idle_timeout > 0:
        idle_limit = max(0.0, idle_timeout - (now - last_output))
        if idle_limit < wait_limit:
          wait_limit = idle_limit
          limit_reason = f'idle timeout ({idle_timeout}s without guest output)'
      try:
        proc.wait(timeout=wait_limit)
      except subprocess.TimeoutExpired:
        timed_out_reason = limit_reason
  finally:
    try:
      if timed_out_reason is not None:
        if reason_file:
          with open(reason_file, 'w', encoding='utf-8') as f:
            f.write(timed_out_reason)
        if timeout_prefix:
          print(f'{timeout_prefix}: {timed_out_reason}', file=sys.stderr)
    finally:
      try:
        if proc.poll() is None:
          proc.terminate()
          try:
            proc.wait(timeout=2)
          except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
      finally:
        proc.stdout.close()

  if timed_out_reason is not None:
    return 124

  rc = proc.wait()
  return rc if rc >= 0 else 128 + (-rc)


def main(argv: list[str] | None = None) -> int:
  args = parse_args(sys.argv[1:] if argv is None else argv)
  return run_with_watchdog(
      cmd=args.command,
      overall_timeout=args.overall_timeout,
      idle_timeout=args.idle_timeout,
      reason_file=args.reason_file,
      timeout_prefix=args.timeout_prefix,
  )


if __name__ == '__main__':
  sys.exit(main())
