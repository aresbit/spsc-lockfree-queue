#!/usr/bin/env python3
"""Run a command on the remote test box via pexpect.

Usage:
  remote.py <cmd>            -> ssh and run <cmd>, dump stdout
  remote.py --put SRC DST    -> scp SRC to DST on remote
  remote.py --get SRC DST    -> scp SRC from remote to DST locally
"""
import sys, os, argparse

sys.path.insert(0, "/usr/lib/python3/dist-packages")
import pexpect

# Configure the remote test box via environment variables, e.g.:
#   export SPSC_REMOTE_HOST=1.2.3.4 SPSC_REMOTE_PORT=22 \
#          SPSC_REMOTE_USER=builder SPSC_REMOTE_PASS=...
HOST = os.environ.get("SPSC_REMOTE_HOST", "")
PORT = os.environ.get("SPSC_REMOTE_PORT", "22")
USER = os.environ.get("SPSC_REMOTE_USER", "")
PASS = os.environ.get("SPSC_REMOTE_PASS", "")

if not (HOST and USER):
    sys.exit("set SPSC_REMOTE_HOST / SPSC_REMOTE_USER (and SPSC_REMOTE_PASS) env vars")


def _spawn(cmd: str, timeout: int = 60) -> int:
    child = pexpect.spawn(
        cmd, encoding="utf-8", timeout=timeout, dimensions=(40, 200)
    )
    child.logfile_read = sys.stdout

    # Pump until exit / EOF.
    while True:
        i = child.expect(
            [pexpect.EOF,
             pexpect.TIMEOUT,
             "yes/no",
             "[Pp]assword[: ]"],
            timeout=timeout)
        if i == 0:
            break
        elif i == 1:
            print("\n[remote.py] timeout waiting for output", file=sys.stderr)
            child.close(force=True)
            return 124
        elif i == 2:
            child.sendline("yes")
        elif i == 3:
            child.sendline(PASS)

    child.close()
    return child.exitstatus or 0


def cmd_run(args):
    ssh = (
        f"ssh -o StrictHostKeyChecking=accept-new "
        f"-o UserKnownHostsFile=~/.ssh/known_hosts "
        f"-p {PORT} {USER}@{HOST} {args.shell_cmd}"
    )
    return _spawn(ssh, timeout=args.timeout)


def cmd_put(args):
    dst = args.dst.replace("~", f"/home/{USER}")
    scp = (
        f"scp -o StrictHostKeyChecking=accept-new "
        f"-o UserKnownHostsFile=~/.ssh/known_hosts "
        f"-P {PORT} -r {args.src} {USER}@{HOST}:{dst}"
    )
    return _spawn(scp, timeout=args.timeout)


def cmd_get(args):
    src = args.src.replace("~", f"/home/{USER}")
    scp = (
        f"scp -o StrictHostKeyChecking=accept-new "
        f"-o UserKnownHostsFile=~/.ssh/known_hosts "
        f"-P {PORT} -r {USER}@{HOST}:{src} {args.dst}"
    )
    return _spawn(scp, timeout=args.timeout)


def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest="op", required=True)

    pr = sub.add_parser("run")
    pr.add_argument("shell_cmd", help="Quoted shell command to execute")
    pr.add_argument("--timeout", type=int, default=120)
    pr.set_defaults(fn=cmd_run)

    pp = sub.add_parser("put")
    pp.add_argument("src")
    pp.add_argument("dst")
    pp.add_argument("--timeout", type=int, default=300)
    pp.set_defaults(fn=cmd_put)

    pg = sub.add_parser("get")
    pg.add_argument("src")
    pg.add_argument("dst")
    pg.add_argument("--timeout", type=int, default=300)
    pg.set_defaults(fn=cmd_get)

    args = p.parse_args()
    rc = args.fn(args)
    sys.exit(rc)


if __name__ == "__main__":
    main()
