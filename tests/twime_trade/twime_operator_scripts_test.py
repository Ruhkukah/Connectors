#!/usr/bin/env python3
"""Checks scripts/twime: seal.sh, preflight.sh and run.sh refuse every difference from the sealed deployment.

Uses a stand-in runner and DRY_RUN, so nothing is started or sent. usage: twime_operator_scripts_test.py <scripts/twime>
"""

import hashlib
import json
import re
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time

SCRIPTS = os.path.abspath(sys.argv[1])
LOGIN = "test-login-secret-7f3a"
failures = []


def sha256(path):
    with open(path, "rb") as handle:
        return hashlib.sha256(handle.read()).hexdigest()


def write(path, text, mode=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as handle:
        handle.write(text)
    if mode is not None:
        os.chmod(path, mode)


def run(args, env_extra=None):
    env = dict(os.environ)
    env.pop("GO", None)
    env.pop("TERM_AT", None)
    env.update(env_extra or {})
    done = subprocess.run(["sh"] + args, capture_output=True, text=True, env=env)
    return done.returncode, done.stdout + done.stderr


def expect(name, result, ok, text):
    code, output = result
    if (code == 0) != ok or text not in output:
        failures.append(f"{name}: exit {code}, wanted {'success' if ok else 'failure'} with {text!r}\n{output}")
    if LOGIN in output:
        failures.append(f"{name}: printed the login")


def unlock(path):
    for root, dirs, files in os.walk(path):
        os.chmod(root, 0o755)
        for f in files:
            os.chmod(os.path.join(root, f), 0o644 if not f.endswith(".sh") else 0o755)


def main():
    top = tempfile.mkdtemp(prefix="twime-ops-")
    try:
        build = os.path.join(top, "build")
        runner = os.path.join(build, "moex_twime_cert_runner")
        write(runner, "#!/bin/sh\necho stand-in runner\n", 0o755)
        write(os.path.join(build, "COMMIT"), "f657bddb2c20a8a06caefbeec8e3e1c305ad031f\n")
        write(os.path.join(build, "BINARY.sha256"), f"{sha256(runner)}  moex_twime_cert_runner\n")
        work = os.path.join(top, "work")
        write(os.path.join(work, "private", "login"), LOGIN + "\n", 0o600)
        mark = os.path.join(work, "state.mark")
        write(mark, "reserved_up_to=5000\n")
        os.makedirs(os.path.join(work, "runs"))
        conf_text = (
            f"WORK_DIR={work}\nLOGIN_FILE=private/login\nMARK_FILE=state.mark\nACCOUNT=TST0001\nRUNS_DIR=runs\n"
            "T0_NAME=localhost\nT0_IP=127.0.0.1\nT0_PORT=59000\nT1_NAME=localhost\nT1_IP=127.0.0.1\nT1_PORT=9000\n"
            "CHECK_NTP=no\nFORBIDDEN_IPS=\"192.0.2.98 192.0.2.99\"\n"
        )
        conf = os.path.join(top, "twime_ops.conf")
        write(conf, conf_text)
        plan = os.path.join(top, "test.plan")
        # The test seals its own copy of the scripts so the order scripts' DRAFT lines can be removed.
        scripts = os.path.join(top, "scripts-twime")
        shutil.copytree(SCRIPTS, scripts)
        for name in os.listdir(os.path.join(scripts, "order-scripts")):
            path = os.path.join(scripts, "order-scripts", name)
            write(path, "".join(l for l in open(path) if not l.startswith("# DRAFT")))
        write(plan, "order pc t1 order-scripts/place-cancel-1lot.txt 4519450 1\n"
                    "hold h t1 60000 1000\n"
                    "hold five t0 6000 1200 last-five\n"
                    "hold full t0 8000 1200 recovery 59001\n"
                    "hold wrong t0 8000 1200 recovery 59000\n"
                    "order flat t1 order-scripts/flat.txt 4519450 1\n")
        seal = os.path.join(scripts, "seal.sh")
        marker = os.path.join(top, "evaluated-settings")
        unsafe = os.path.join(top, "unsafe.conf")
        write(unsafe, conf_text.replace("TST0001", f"$(touch {marker})"))
        expect("seal with nonliteral setting", run([seal, build, "unsafe", plan, unsafe]), True, "SEALED")
        expect("preflight rejects shell syntax", run([os.path.join(build, "seal-unsafe", "preflight.sh")]),
               False, "invalid setting value")
        if os.path.exists(marker):
            failures.append("settings were evaluated as shell commands")

        # Sealing.
        repo_seal = os.path.join(SCRIPTS, "seal.sh")
        expect("seal refuses the by-limit plan, which MOEX refuses for this login",
               run([repo_seal, build, "x", os.path.join(SCRIPTS, "plans", "by-limit.plan"), conf]), False,
               "the plan is marked DRAFT")
        expect("seal accepts the Monday plan as it ran",
               run([repo_seal, build, "monday", os.path.join(SCRIPTS, "plans", "monday.plan"), conf]), True,
               "entries: hold-30m place-cancel flat-alz6")
        expect("seal accepts the all-futures plan with its run-day price",
               run([repo_seal, build, "all-futures", os.path.join(SCRIPTS, "plans", "all-futures.plan"), conf]), True,
               "entries: all-futures flat-futures")
        draft_plan = os.path.join(top, "draft.plan")
        write(draft_plan, "# DRAFT\nhold h t1 60000 1000\n")
        expect("seal refuses a DRAFT plan", run([seal, build, "x", draft_plan, conf]), False, "the plan is marked DRAFT")
        # An order script whose price is not yet checked carries a DRAFT line, which blocks the seal.
        draft_script = os.path.join(scripts, "order-scripts", "draft-price.txt")
        write(draft_script, "# DRAFT: price not yet checked against the day's limits.\n"
                            "new a buy 4750 day expect=accepted\n")
        write(draft_plan, "order d t1 order-scripts/draft-price.txt 4519450 1\n")
        expect("seal refuses an order script marked DRAFT", run([seal, build, "x", draft_plan, conf]), False,
               "order-scripts/draft-price.txt is marked DRAFT")
        os.remove(draft_script)
        bad_plan = os.path.join(top, "bad.plan")
        write(bad_plan, "order pc prod order-scripts/flat.txt 4519450 1\n")
        expect("seal refuses an unknown environment", run([seal, build, "x", bad_plan, conf]), False, "t0 or t1")
        write(bad_plan, "order pc t1 order-scripts/flat.txt 4519450 5000\n")
        expect("seal refuses a quantity over 1000", run([seal, build, "x", bad_plan, conf]), False, "1..1000")
        write(bad_plan, "order pc t1 ../flat.txt 4519450 1\n")
        expect("seal refuses a script outside order-scripts", run([seal, build, "x", bad_plan, conf]), False,
               "order-scripts/<file>")
        nocommit = os.path.join(top, "nocommit")
        shutil.copytree(build, nocommit)
        os.remove(os.path.join(nocommit, "COMMIT"))
        expect("seal refuses a build with no commit", run([seal, nocommit, "x", plan, conf]), False, "no COMMIT")
        expect("seal makes a seal", run([seal, build, "t", plan, conf]), True, "SEALED")
        expect("seal never reuses a name", run([seal, build, "t", plan, conf]), False, "already exists")
        sealed = os.path.join(build, "seal-t")
        pre = os.path.join(sealed, "preflight.sh")
        run_sh = os.path.join(sealed, "run.sh")

        # Pre-flight on an intact seal.
        expect("preflight passes", run([pre]), True, "PREFLIGHT OK")
        code, output = run([pre])
        if not re.search(r"PREFLIGHT OK \d\d:\d\d:\d\d MSK", output) or "not set" in output or "unbound" in output:
            failures.append(f"preflight must print its time with no shell error\n{output}")
        expect("preflight passes for an entry", run([pre, "pc"]), True, "entry=pc")
        expect("preflight refuses an entry outside the plan", run([pre, "nope"]), False, "no entry 'nope'")

        prior = os.path.join(work, "runs", "previous")
        prior_state = os.path.join(prior, "state", "twime_test_t0.state")
        write(prior_state, "next_expected_inbound_seq=42\n")
        write(os.path.join(prior, "drop.summary.json"), json.dumps(dict(
            profile_id="twime_test_t0", security_id="4519450", outcome="passed", outcome_unknown="false",
            session_closed_cleanly="false", bought_qty="0", sold_qty="0", orders_possibly_resting="42",
            step_1_order_id="42", step_2="disconnect")))
        recovery = os.path.join(top, "resume.plan")
        write(recovery, "order recover t0 order-scripts/recover.txt 4519450 1\n")
        cancel = os.path.join(scripts, "order-scripts", "recover.txt")
        write(cancel, "cancel-id 41 expect=cancelled\n")
        expect("reject unrelated order", run([seal, build, "resume", recovery, conf, prior]), False, "does not match")
        write(cancel, "cancel-id 42 expect=cancelled\n")
        expect("seal a targeted resume", run([seal, build, "resume", recovery, conf, prior]), True, "SEALED")
        if sha256(prior_state) != sha256(os.path.join(build, "seal-resume", "resume.state")):
            failures.append("a sealed resume must preserve the previous sequence cursor")

        # run.sh: the command line comes only from sealed files.
        term_at = str(int(time.time()) + 600)
        go = {"GO": "owner: yes", "TERM_AT": term_at, "DRY_RUN": "1"}
        code, output = run([run_sh, "pc"], go)
        expect("dry run of an order entry", (code, output), True, "DRY RUN, nothing started")
        if "no earlier session log in runs; pause before login: 0 s" not in output:
            failures.append(f"a first run must report no earlier session and no pause\n{output}")
        if "TST0001" in output or "127.0.0.1" in output or "private/login" in output:
            failures.append("dry run exposed private settings")
        for part in ("--endpoint-host [REDACTED] --endpoint-port 9000", "--order-security-id 4519450",
                     "--order-max-quantity 1", "--cl-ord-id-file state.mark",
                     f"--order-script {sealed}/order-scripts/place-cancel-1lot.txt", "--armed-test-order-send"):
            if part not in output:
                failures.append(f"dry run command line lacks {part!r}\n{output}")
        code, output = run([run_sh, "h"], go)
        expect("dry run of a hold entry", (code, output), True, "--hold-ms 60000 --keepalive-ms 1000")
        if "--armed-test-order-send" in output:
            failures.append("a hold entry must not arm order sending")
        for entry, mode, port in (("five", "last-five", "59000"), ("full", "recovery", "59001")):
            code, output = run([run_sh, entry], go)
            expect("sealed " + mode, (code, output), True, "--replay-mode " + mode)
            if "--armed-test-order-send" in output or "--endpoint-port " + port + " " not in output:
                failures.append("replay must be session-only on the selected port")
        expect("transaction port on Recovery", run([run_sh, "wrong"], go), False, "distinct T0 Recovery port")
        for bad in ("t0 8000 1200 recovery 65536", "t1 8000 1200 recovery 59001", "t0 8000 1200 last-five 59001"):
            invalid = os.path.join(top, "bad-replay.plan")
            write(invalid, "hold bad " + bad + "\n")
            expect("invalid replay", run([seal, build, "bad", invalid, conf]), False, "FAIL")
        expect("run refuses an entry outside the plan", run([run_sh, "nope"], go), False, "no entry 'nope'")
        expect("run needs GO", run([run_sh, "pc"], {"TERM_AT": term_at, "DRY_RUN": "1"}), False, "GO must quote")
        expect("run needs TERM_AT", run([run_sh, "pc"], {"GO": "yes", "DRY_RUN": "1"}), False, "TERM_AT must be")
        expect("run refuses a TERM_AT in the past",
               run([run_sh, "pc"], {"GO": "yes", "TERM_AT": "1000", "DRY_RUN": "1"}), False, "less than 30 s")

        # The all-futures plan seals once its price is set (this copy has no DRAFT lines) and runs only its scripts.
        expect("seal makes the all-futures seal once its price is set",
               run([seal, build, "af", os.path.join(scripts, "plans", "all-futures.plan"), conf]), True,
               "entries: all-futures flat-futures")
        af = os.path.join(build, "seal-af")
        for entry, script_name in (("all-futures", "all-futures-1lot.txt"), ("flat-futures", "flat-all-futures.txt")):
            code, output = run([os.path.join(af, "run.sh"), entry], go)
            expect(f"dry run of {entry}", (code, output), True, "DRY RUN, nothing started")
            for part in (f"--order-script {af}/order-scripts/{script_name}", "--order-security-id 4519450",
                         "--order-max-quantity 1", "--armed-test-order-send"):
                if part not in output:
                    failures.append(f"{entry} dry run lacks {part!r}\n{output}")

        # A real start with the stand-in runner: launch record, exit code and ledger.
        live = {"GO": "owner: yes", "TERM_AT": term_at}
        code, output = run([run_sh, "pc"], live)
        expect("an order entry starts the runner", (code, output), True, "exit=0 at")
        if "stand-in runner" not in output:
            failures.append(f"run.sh did not show the runner's output\n{output}")
        launches = [f for f in os.listdir(os.path.join(work, "runs")) if f.endswith(".launch.txt")]
        if len(launches) != 1:
            failures.append(f"expected one launch record, found {launches}")
        else:
            launch = open(os.path.join(work, "runs", launches[0])).read()
            if "TST0001" in launch or "127.0.0.1" in launch or "private/login" in launch:
                failures.append("launch metadata exposed private settings")
            for part in ('owner_go="owner: yes"', "manifest_sha256=", "argv=", "--order-security-id 4519450", "pid=",
                         "pause before login: 0 s"):
                if part not in launch:
                    failures.append(f"launch record lacks {part!r}\n{launch}")
            if not re.search(r"^start \d\d:\d\d:\d\d MSK, TERM at \d\d:\d\d:\d\d MSK", launch):
                failures.append(f"launch record lacks its times\n{launch}")
        ledger = os.path.join(work, "state.mark.ledger")
        if not os.path.exists(ledger) or "reserved_up_to=5000" not in open(ledger).read():
            failures.append("an order run must append the mark to the ledger")
        # The next login, right after that run, waits until 5 s after the last session's log: MOEX refuses a login
        # within a second of the previous one (TooFastReconnect).
        started = time.monotonic()
        code, output = run([run_sh, "h"], live)
        took = time.monotonic() - started
        expect("a hold entry starts the runner", (code, output), True, "exit=0 at")
        pause = re.search(r"written -?\d+ s ago; pause before login: (\d+) s", output)
        if not pause or not 1 <= int(pause.group(1)) <= 5 or took < int(pause.group(1)) - 0.5:
            failures.append(f"a login right after a session must wait first (took {took:.1f} s)\n{output}")
        if open(ledger).read().count("reserved_up_to=") != 1:
            failures.append("a hold run must not touch the ledger")
        os.remove(ledger)

        def clear_runs():
            for f in os.listdir(os.path.join(work, "runs")):
                path = os.path.join(work, "runs", f)
                shutil.rmtree(path) if os.path.isdir(path) else os.remove(path)

        clear_runs()

        # The pause counts any earlier session log (T0 and T1 share one login), caps at 5 s, and a dry run only
        # reports it.
        log = os.path.join(work, "runs", "t0-other-1", "twime_test_t0.cert.log")
        write(log, "IN Terminate\n")
        future = time.time() + 600
        os.utime(log, (future, future))
        started = time.monotonic()
        code, output = run([run_sh, "pc"], go)
        expect("a dry run reports the pause", (code, output), True, "pause before login: 5 s")
        if time.monotonic() - started > 4:
            failures.append(f"a dry run must not take the pause\n{output}")
        old = time.time() - 120
        os.utime(log, (old, old))
        expect("no pause once the last session ended 5 s or more ago", run([run_sh, "pc"], go), True,
               "s ago; pause before login: 0 s")
        clear_runs()

        # Every difference from the seal stops the run.
        original = open(runner).read()
        write(runner, original + "# changed\n")
        expect("preflight refuses a different runner", run([pre]), False, "runner differs")
        expect("run refuses a different runner", run([run_sh, "pc"], go), False, "runner differs")
        write(runner, original)
        unlock(sealed)
        script = os.path.join(sealed, "order-scripts", "place-cancel-1lot.txt")
        script_text = open(script).read()
        write(script, script_text.replace("4750", "4751"))
        expect("preflight refuses a changed order script", run([pre]), False,
               "order-scripts/place-cancel-1lot.txt differs")
        write(script, script_text)
        write(os.path.join(sealed, "order-scripts", "extra.txt"), "mass-cancel all-futures expect=mass-cancelled\n")
        expect("preflight refuses an added file", run([pre]), False, "added or removed")
        os.remove(os.path.join(sealed, "order-scripts", "extra.txt"))
        conf_sealed = os.path.join(sealed, "twime_ops.conf")
        write(conf_sealed, conf_text.replace("T1_IP=127.0.0.1", "T1_IP=192.0.2.99"))
        expect("preflight refuses edited settings", run([pre]), False, "twime_ops.conf differs")
        write(conf_sealed, conf_text)
        expect("preflight passes again once restored", run([pre]), True, "PREFLIGHT OK")
        nomanifest = os.path.join(build, "seal-copy")
        shutil.copytree(sealed, nomanifest)
        os.remove(os.path.join(nomanifest, "MANIFEST"))
        expect("preflight refuses a folder with no MANIFEST", run([os.path.join(nomanifest, "preflight.sh")]), False,
               "no MANIFEST")

        # A production address is refused even when sealed.
        write(conf, conf_text.replace("T1_IP=127.0.0.1", "T1_IP=192.0.2.99"))
        expect("seal of production settings", run([seal, build, "prod", plan, conf]), True, "SEALED")
        expect("preflight refuses a production address", run([os.path.join(build, "seal-prod", "preflight.sh")]),
               False, "production address")
        write(conf, conf_text.replace('FORBIDDEN_IPS="192.0.2.98 192.0.2.99"', 'FORBIDDEN_IPS='))
        expect("seal of settings with no production list", run([seal, build, "nolist", plan, conf]), True, "SEALED")
        expect("preflight refuses settings with no production list",
               run([os.path.join(build, "seal-nolist", "preflight.sh")]), False, "has no FORBIDDEN_IPS")
        write(conf, conf_text)

        # The login file.
        login = os.path.join(work, "private", "login")
        os.chmod(login, 0o644)
        expect("preflight refuses a readable login file", run([pre]), False, "mode is not 600")
        os.chmod(login, 0o600)

        # The ClOrdID mark: missing, behind the ledger, or behind a recent run.
        os.rename(mark, mark + ".away")
        expect("preflight refuses a missing mark", run([pre]), False, "is missing")
        os.rename(mark + ".away", mark)
        write(mark + ".ledger", "2026-12-11T19:00:00Z reserved_up_to=6000 run=runs/x\n")
        expect("preflight refuses a mark behind the ledger", run([pre]), False, "below the ledger")
        os.remove(mark + ".ledger")
        write(os.path.join(work, "runs", "t1-pc-1", "t1-pc-1.cert.log"),
              "order-script: accepted: ClOrdID 5000, OrderID 1, price 4750\n")
        expect("preflight refuses a mark not above a used ClOrdID", run([pre]), False, "not above ClOrdID 5000")
        write(mark, "reserved_up_to=5001\n")
        expect("preflight passes with the mark ahead", run([pre]), True, "PREFLIGHT OK")
    finally:
        for path in (os.path.join(top, "build"),):
            if os.path.isdir(path):
                unlock(path)
        shutil.rmtree(top, ignore_errors=True)

    if failures:
        print("\n\n".join(failures))
        return 1
    print("twime operator scripts: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
