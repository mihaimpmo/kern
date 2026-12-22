#!/usr/bin/env python3
"""Kern test runner (`make test`).

1. selftest: boots the test ISO (pid 1 = `selftest`, `qemu-exit` on the
   kernel command line) on several CPU models and CPU counts. selftest exits with its number
   of failures, which the kernel hands to QEMU's isa-debug-exit device, so
   QEMU's exit status is the verdict: (code << 1) | 1, i.e. 1 means all passed.

2. shell: boots the normal ISO, types commands through the QEMU monitor's
   `sendkey` (the kernel only reads the PS/2 keyboard, not serial) and waits
   for the expected output in the serial log.

usage: run.py KERN_ISO TEST_ISO
"""
import os
import re
import subprocess
import sys
import tempfile
import time

QEMU = ["qemu-system-x86_64", "-M", "q35", "-m", "512M", "-display", "none", "-no-reboot"]
# (CPU model, CPU count, with a disk). max has SMEP/SMAP/UMIP, qemu64 has
# none. One run has no disk, to cover booting without one.
CONFIGS = [("qemu64", 1, False), ("max", 4, True), ("qemu64", 4, True)]
DISK_MIB = 32
KFS_TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools", "kfs.py")
BOOT_TIMEOUT = 60
STEP_TIMEOUT = 15

ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")


ERASED = re.compile(r"[^\n\x08]\x08")


def clean(text):
    """The log as a screen would show it: no colours, and backspaces applied."""
    text = ANSI.sub("", text).replace("\r", "")
    while "\x08" in text:
        text, n = ERASED.subn("", text)
        if n == 0:
            break
    return text


def read_log(path):
    try:
        with open(path, "rb") as f:
            return clean(f.read().decode("utf-8", "replace"))
    except FileNotFoundError:
        return ""


def machine(cpu, smp, disk=None):
    """QEMU options for a CPU model and count, and an NVMe disk image; several
    vCPUs run on several host threads, so they really run in parallel."""
    opts = ["-cpu", cpu, "-smp", str(smp)] + (["-accel", "tcg,thread=multi"] if smp > 1 else [])
    if disk:
        opts += ["-drive", f"file={disk},format=raw,if=none,id=disk", "-device", "nvme,serial=kern,drive=disk"]
    return opts


def kfs(*args):
    return subprocess.run([sys.executable, "-I", KFS_TOOL, *args], capture_output=True, text=True)


def make_disk(workdir, name):
    path = os.path.join(workdir, name)
    result = kfs("mkfs", path, str(DISK_MIB))
    if result.returncode != 0:
        sys.exit(f"cannot create a test disk: {result.stderr}")
    return path


def check_disk(path, name):
    """The kernel's writes must leave a consistent filesystem."""
    result = kfs("check", path)
    if result.returncode != 0:
        print(f"  {name}: the disk image is inconsistent:")
        print(indent(result.stdout + result.stderr))
        return False
    return True


def run_selftest(iso, cpu, smp, workdir, disk=None, tag=""):
    name = f"{cpu} x{smp}" + (" + disk" if disk else "") + tag
    log = os.path.join(workdir, f"selftest-{cpu}-{smp}{tag.strip()}.log")
    cmd = QEMU + machine(cpu, smp, disk) + ["-cdrom", iso, "-serial", f"file:{log}",
                                            "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
    try:
        status = subprocess.run(cmd, stdin=subprocess.DEVNULL, timeout=BOOT_TIMEOUT).returncode
    except subprocess.TimeoutExpired:
        status = None
    text = read_log(log)
    summary = re.search(r"selftest: (\d+) checks, (\d+) failed", text)
    online = re.search(r"(\d+) CPU\(s\) online", text)
    passed = status == 1 and summary is not None and summary.group(2) == "0"
    if online is None or int(online.group(1)) != smp:
        print(f"  selftest on {name}: expected {smp} CPU(s) online, log says {online and online.group(1)}")
        passed = False
    if passed:
        print(f"  selftest on {name}: {summary.group(1)} checks passed")
    else:
        why = "timed out" if status is None else f"QEMU exit status {status}"
        print(f"  selftest on {name}: FAILED ({why})")
        failures = [l for l in text.splitlines() if l.startswith("not ok") or "PANIC" in l]
        print("\n".join("    " + l for l in failures) or indent(text))
    if disk and not check_disk(disk, name):
        passed = False
    return passed, text


def run_persistence(iso, workdir):
    """Two boots on one disk: the second must see what the first wrote."""
    disk = make_disk(workdir, "persist.img")
    first, _ = run_selftest(iso, "qemu64", 1, workdir, disk, " (boot 1)")
    second, text = run_selftest(iso, "qemu64", 1, workdir, disk, " (boot 2)")
    remembered = "# disk has seen 1 earlier boot(s)" in text
    if not remembered:
        print("  persistence: FAILED (the second boot didn't see the first one's file)")
    else:
        print("  persistence: the second boot sees the first boot's data")
    return first and second and remembered


# ---------------------------------------------------------------- shell test

KEYS = {" ": "spc", "&": "shift-7", "-": "minus", ".": "dot", "/": "slash", "_": "shift-minus",
        ">": "shift-dot", "<": "shift-comma", "|": "shift-backslash", "(": "shift-9", ")": "shift-0",
        "*": "shift-8", "=": "equal", ",": "comma", '"': "shift-apostrophe", "$": "shift-4", "?": "shift-slash",
        "{": "shift-bracket_left", "}": "shift-bracket_right", "[": "bracket_left", "]": "bracket_right", "!": "shift-1"}
TOKENS = {"<up>": "up", "<down>": "down", "<esc>": "esc", "<bs>": "backspace", "<ctrl-c>": "ctrl-c", "<ctrl-d>": "ctrl-d"}

# (what to type, regex that must newly appear in the output). Typed text is
# followed by Enter unless it ends in a key token. PROMPT matches any prompt,
# for commands whose effect is checked by a later step.
PROMPT = r"kern:\S*> "
# A step that just waits a moment.
PAUSE = "<pause>"
SHELL_STEPS = [
    ("echo hello   world", r"^hello world$"),
    ("hello 2", r"hello from process \d+ \(2/2\)"),
    ("hello x", r"usage: hello \[count\]"),
    ("chello kern", r'argv\[1\] = "kern"'),     # a C program, on musl
    ("sh -c echo two words | wc -w", r"^2$"),   # the shell as sh, from the shell
    ("lua -v", r"^Lua 5\.4\.7"),
    # Lua's own prompt: it reads the console in canonical mode, so what is
    # typed is echoed and edited by the kernel, and Ctrl+D ends the input.
    ("lua", r"^> $"),
    ('print(6*7, "kern")', r'^> print\(6\*7, "kern"\)\n42\tkern$'),
    ("print(12<bs><bs>3)", r"^> print\(3\)\n3$"),
    ("<ctrl-d>", PROMPT),
    ("crash", r"killed by SIGSEGV"),
    ("no-such-thing", r"no-such-thing: command not found"),
    ("<up><up>", r"kern:/> crash$"),        # history recall redraws the line
    ("", r"killed by SIGSEGV"),              # ...and Enter runs it again
    ("history", r"^\s+\d+\s+no-such-thing$"),
    ("exec no-such-thing", r"exec: no-such-thing: no such file or directory"),
    ("hello 1 &", r"\[\d+\] started in background"),
    ("ps", r"PID\s+PPID\s+STATE\s+CPU\s+NAME"),
    ("echo esc<esc>ok", r"^escok$"),         # a lone Esc doesn't eat keys
    ("ls /bin", r"^selftest$"),
    ("echo some text > /tmp/note", PROMPT),
    ("echo more >> /tmp/note", PROMPT),
    ("cat /tmp/note", r"^some text\nmore$"),
    ("cat < /tmp/note", r"^some text\nmore$"),
    ("mkdir /tmp/dir", PROMPT),
    ("cd /tmp", r"kern:/tmp> "),
    ("pwd", r"^/tmp$"),
    ("ls", r"^dir/\nnote$"),
    ("rm note dir", PROMPT),
    ("cat note", r"cat: note: no such file or directory"),
    ("cd nowhere", r"cd: nowhere: no such file or directory"),
    ("echo piped words | cat", r"^piped words$"),
    ("ls /bin | wc -l", r"^22$"),
    ("echo a b c | cat | wc -w", r"^3$"),
    ("date", r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d UTC$"),
    # Variables: expanded by the shell, and the environment of programs.
    ("GREETING=hello", PROMPT),
    ("echo $GREETING, ${GREETING}!", r"^hello, hello!$"),
    ("env", r"^GREETING=hello$"),
    ("WHO=kern env | wc -l", r"^2$"),        # for that command only...
    ("env | wc -l", r"^1$"),
    ('lua -e print(os.getenv("GREETING"))', r"^hello$"),   # ...and to C programs
    ("ctest exit 7", PROMPT),
    ("echo $?", r"^7$"),
    ("unset GREETING", PROMPT),
    ("echo [$GREETING]", r"^\[\]$"),
    # Ctrl+C interrupts the foreground job (once it has started: a key
    # pressed before that is just input, as on any terminal)...
    ("sleep 100", r"> sleep 100$"),
    (PAUSE, None),
    ("<ctrl-c>", r"^\^C$"),
    ("cat", r"> cat$"),
    (PAUSE, None),
    ("<ctrl-c>", r"^\^C$"),
    ("echo partial<ctrl-c>", r"echo partial\^C$"),  # ...or abandons the line
    ("spin | wc -l", r"> spin \| wc -l$"),
    (PAUSE, None),
    ("<ctrl-c>", r"^\^C$"),                 # every process in the pipeline
    # Header, init, ps, and wc if it has started by the time ps lists the
    # tasks (ps may run at once on another CPU): no spin left over.
    ("ps | wc -l", r"^[34]$"),
    # The disk.
    ("echo kept on disk > /disk/note", PROMPT),
    ("cat /disk/note", r"^kept on disk$"),
    ("mv /disk/note /disk/renamed", PROMPT),
    ("ls -l /disk", r"^\s+13  \d{4}-\d\d-\d\d \d\d:\d\d:\d\d  renamed$"),
    ("df", r"^/disk\s+\d+\s+\d+\s+\d+\s+\d+%\s+\d+$"),
    ("mv /disk/renamed /tmp", r"can't move between filesystems"),
]


def keys_for(text):
    i = 0
    while i < len(text):
        for token, key in TOKENS.items():
            if text.startswith(token, i):
                yield key
                i += len(token)
                break
        else:
            c = text[i]
            yield "shift-" + c.lower() if c.isupper() else KEYS.get(c, c)
            i += 1


def count(pattern, text):
    return len(re.findall(pattern, text, re.M))


def wait_for(log, pattern, at_least, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if count(pattern, read_log(log)) >= at_least:
            return True
        time.sleep(0.2)
    return False


def run_shell(iso, workdir):
    log = os.path.join(workdir, "shell.log")
    disk = make_disk(workdir, "shell.img")
    cmd = QEMU + machine("max", 2, disk) + ["-cdrom", iso, "-serial", f"file:{log}", "-monitor", "stdio"]
    qemu = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)

    def monitor(line):
        qemu.stdin.write(line + "\n")
        qemu.stdin.flush()

    ok = True
    try:
        if not wait_for(log, PROMPT, 1, BOOT_TIMEOUT):
            print("  shell: FAILED (no prompt)")
            print(indent(read_log(log)))
            return False
        for typed, expect in SHELL_STEPS:
            if typed == PAUSE:
                time.sleep(1)
                continue
            seen = count(expect, read_log(log))
            for key in keys_for(typed):
                monitor("sendkey " + key)
                time.sleep(0.05)
            if not any(typed.endswith(t) for t in TOKENS):
                monitor("sendkey ret")
            if not wait_for(log, expect, seen + 1, STEP_TIMEOUT):
                print(f"  shell: FAILED at {typed!r}: no {expect!r}")
                print(indent("\n".join(read_log(log).splitlines()[-15:])))
                ok = False
                break
        if ok:
            print(f"  shell: {sum(t != PAUSE for t, _ in SHELL_STEPS)} steps passed")
    finally:
        monitor("quit")
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            qemu.kill()
    return ok


def indent(text):
    return "\n".join("    " + l for l in text.splitlines())


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    kern_iso, test_iso = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="kern-test-") as workdir:
        results = []
        for cpu, smp, with_disk in CONFIGS:
            disk = make_disk(workdir, f"{cpu}-{smp}.img") if with_disk else None
            results.append(run_selftest(test_iso, cpu, smp, workdir, disk)[0])
        results.append(run_persistence(test_iso, workdir))
        results.append(run_shell(kern_iso, workdir))
    if all(results):
        print("all tests passed")
    else:
        sys.exit("some tests FAILED")


if __name__ == "__main__":
    main()
