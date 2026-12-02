#!/usr/bin/env pytest

#
# A grid type that names its own GAHP: grid_resource = <type> [<args>] runs
# the GAHP that <type>_GAHP names, with <args> as its arguments, speaking the
# blahp's protocol. "batch <type>" keeps working. condor_submit refuses a type
# with no <type>_GAHP, and the gridmanager holds such a job.
#

import json
import sys
import textwrap
import time

import htcondor2 as htcondor

from ornithology import (
    standup,
    action,
    Condor,
    ClusterState,
)

import logging
logger = logging.getLogger(__name__)
logger.setLevel(logging.DEBUG)


# A GAHP that speaks just enough of the blahp's protocol: every job
# completes at once with exit code 0. It appends its arguments, and each
# submit ad's gridtype, to files next to itself.
FAKE_GAHP = r'''
import json, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(HERE, "gahp-args.jsonl"), "a") as f:
    f.write(json.dumps(sys.argv[1:]) + "\n")

EOL = "\r\n"
out = sys.stdout
results = []
async_mode = False
notify = False
next_id = 0

def esc(s):
    return "".join("\\" + c if c in " \\\r\n" else c for c in s)

def split(line):
    args, cur, i = [], "", 0
    while i < len(line):
        c = line[i]
        if c == "\\" and i + 1 < len(line):
            cur += line[i + 1]
            i += 2
            continue
        if c == " ":
            args.append(cur)
            cur = ""
        else:
            cur += c
        i += 1
    args.append(cur)
    return args

def send(fields):
    out.write(" ".join(esc(f) for f in fields) + EOL)
    out.flush()

def enqueue(fields):
    global notify
    results.append(fields)
    if async_mode and notify:
        notify = False
        out.write("R" + EOL)
        out.flush()

out.write("$GahpVersion: 1.8.0 Mar 31 2008 INFN\\ blahpd\\ (poly,new_esc_format) $" + EOL)
out.flush()
for raw in sys.stdin:
    args = split(raw.rstrip("\r\n"))
    cmd = args[0].upper()
    if cmd == "COMMANDS":
        send(["S", "ASYNC_MODE_OFF", "ASYNC_MODE_ON", "BLAH_JOB_CANCEL",
              "BLAH_JOB_STATUS", "BLAH_JOB_SUBMIT", "BLAH_PING", "COMMANDS",
              "QUIT", "RESULTS", "VERSION"])
    elif cmd == "VERSION":
        out.write("S $GahpVersion: 1.8.0 Mar 31 2008 INFN\\ blahpd\\ (poly,new_esc_format) $" + EOL)
        out.flush()
    elif cmd == "ASYNC_MODE_ON":
        async_mode, notify = True, True
        send(["S"])
    elif cmd == "ASYNC_MODE_OFF":
        async_mode = False
        send(["S"])
    elif cmd == "RESULTS":
        lines, results = results, []
        notify = async_mode
        send(["S", str(len(lines))])
        for l in lines:
            send(l)
    elif cmd == "QUIT":
        send(["S"])
        break
    elif cmd == "BLAH_JOB_SUBMIT":
        send(["S"])
        gridtype = ""
        for part in args[2].strip("[]").split(";"):
            k, _, v = part.partition("=")
            if k.strip().lower() == "gridtype":
                gridtype = v.strip().strip('"')
        with open(os.path.join(HERE, "gahp-submits.jsonl"), "a") as f:
            f.write(json.dumps({"argv": sys.argv[1:], "gridtype": gridtype}) + "\n")
        next_id += 1
        enqueue([args[1], "0", "No error", "fake_%d_%d" % (os.getpid(), next_id)])
    elif cmd == "BLAH_JOB_STATUS":
        send(["S"])
        enqueue([args[1], "0", "No Error", "4", "[ExitCode = 0; JobStatus = 4]"])
    elif cmd in ("BLAH_JOB_CANCEL", "BLAH_PING"):
        send(["S"])
        enqueue([args[1], "0", "No error"])
    else:
        send(["E", "Unknown command"])
'''


@standup
def fake_gahp(test_dir):
    path = test_dir / "fake_gahp.py"
    path.write_text("#!" + sys.executable + "\n" + textwrap.dedent(FAKE_GAHP))
    path.chmod(0o755)
    return path


@standup
def condor(test_dir, fake_gahp):
    with Condor(
        local_dir=test_dir / "condor",
        config={
            "FAKE_GAHP": str(fake_gahp),
            "GRIDMANAGER_JOB_PROBE_INTERVAL": "2",
            "GRIDMANAGER_DEBUG": "D_FULLDEBUG",
        },
    ) as condor:
        yield condor


def grid_job(test_dir, grid_resource, **extra):
    description = {
        "universe": "grid",
        "grid_resource": grid_resource,
        "executable": "/bin/true",
        "transfer_executable": "false",
        "log": (test_dir / "grid.log").as_posix(),
    }
    description.update(extra)
    return description


def submits(test_dir):
    p = test_dir / "gahp-submits.jsonl"
    if not p.exists():
        return []
    return [json.loads(l) for l in p.read_text().splitlines() if l]


@action
def own_type_job(condor, test_dir):
    handle = condor.submit(
        description=grid_job(test_dir, "fake https://tenant.example sysA"),
        count=1,
    )
    assert handle.wait(
        condition=ClusterState.all_complete,
        fail_condition=ClusterState.any_held,
        timeout=120,
        verbose=True,
    )
    return handle


@action
def batch_type_job(condor, test_dir, own_type_job):
    handle = condor.submit(
        description=grid_job(test_dir, "batch fake"),
        count=1,
    )
    assert handle.wait(
        condition=ClusterState.all_complete,
        fail_condition=ClusterState.any_held,
        timeout=120,
        verbose=True,
    )
    return handle


class TestGahpGridType:

    def test_own_type_runs_its_gahp_with_its_arguments(self, test_dir, own_type_job):
        jobs = own_type_job.query(projection=["GridJobId"])
        assert jobs[0]["GridJobId"].startswith("batch fake ")
        assert {"argv": ["https://tenant.example", "sysA"], "gridtype": "fake"} in submits(test_dir)

    def test_batch_form_still_works(self, test_dir, batch_type_job):
        assert {"argv": [], "gridtype": "fake"} in submits(test_dir)

    def test_submit_refuses_a_type_without_a_gahp(self, condor, test_dir):
        sub = test_dir / "nosuch.sub"
        sub.write_text(
            "universe = grid\n"
            "grid_resource = nosuch https://tenant.example\n"
            "executable = /bin/true\n"
            "queue\n"
        )
        p = condor.run_command(["condor_submit", sub.as_posix()])
        assert p.returncode != 0
        assert "NOSUCH_GAHP" in p.stdout + p.stderr

    def test_gridmanager_holds_a_type_without_a_gahp(self, condor, test_dir):
        # condor_submit refuses such a job, so make one by editing a held
        # job's grid_resource.
        handle = condor.submit(
            description=grid_job(test_dir, "fake https://tenant.example", hold="true"),
            count=1,
        )
        job_id = str(handle.job_ids[0])
        p = condor.run_command(["condor_qedit", job_id, "GridResource", '"nosuch https://tenant.example"'])
        assert p.returncode == 0, p.stderr
        p = condor.run_command(["condor_release", job_id])
        assert p.returncode == 0, p.stderr
        deadline = time.time() + 120
        reason = None
        while time.time() < deadline:
            ad = handle.query(projection=["HoldReason", "JobStatus"])[0]
            if ad.get("JobStatus") == 5 and "NOSUCH_GAHP" in ad.get("HoldReason", ""):
                reason = ad["HoldReason"]
                break
            time.sleep(1)
        assert reason == "NOSUCH_GAHP not defined"
