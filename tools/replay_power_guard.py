"""Record macOS replay power sources and clean up owned processes on failure."""
import os
from pathlib import Path
import pty
import subprocess
import threading
import time


class PowerError(RuntimeError):
    pass


class PowerState:
    def __init__(self):
        self.ready = threading.Event()
        self.failed = threading.Event()
        self.reason = ""
        self.last_wall = time.time()
        self.last_uptime = time.monotonic()

    def fail(self, reason):
        if not self.failed.is_set():
            self.reason = reason
            self.failed.set()
        self.ready.set()

    def observe(self, line):
        if "Now drawing from" in line:
            # Both sources, and transitions between them, are permitted. The
            # benchmark runner separately enforces the requested LPM setting.
            if not any(source in line for source in ("'AC Power'", "'Battery Power'")):
                self.fail("Unrecognized power source: " + line.strip())
            self.ready.set()
        elif "Error" in line or "failure" in line.lower():
            self.fail("Power notifications unavailable: " + line.strip())

    def check(self):
        wall, uptime = time.time(), time.monotonic()
        # On macOS the monotonic clock stops during system sleep. LPM does not
        # prevent sleep, and a resumed replay is not a continuous timing run.
        if abs((wall - self.last_wall) - (uptime - self.last_uptime)) > 1.0:
            self.fail("System sleep or a wall-clock jump interrupted replay; timing invalid")
        self.last_wall, self.last_uptime = wall, uptime
        if self.failed.is_set():
            raise PowerError(self.reason)


def stop_owned(child):
    if child is None or child.poll() is not None:
        return
    child.terminate()
    try:
        child.wait(timeout=2)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait(timeout=10)


class PowerMonitor:
    def __init__(self, log):
        self.log = Path(log)
        self.state = PowerState()
        self.child = None
        self.awake = None
        self.thread = None
        self.closing = False

    def __enter__(self):
        # pmset buffers pipe output. A private PTY makes notifications immediately visible;
        # it is not a terminal for the emulator and never changes replay input or timing.
        master, slave = pty.openpty()
        try:
            self.child = subprocess.Popen(["/usr/bin/pmset", "-g", "pslog"],
                                          stdout=slave, stderr=slave, stdin=subprocess.DEVNULL)
        except BaseException:
            os.close(master)
            raise
        finally:
            os.close(slave)

        def receive():
            try:
                with os.fdopen(master, encoding="utf-8", errors="replace") as stream, \
                     self.log.open("w") as log:
                    for line in stream:
                        log.write(line)
                        log.flush()
                        self.state.observe(line)
            except OSError as error:
                if not self.closing:
                    self.state.fail("Power watcher I/O failed: " + str(error))
            finally:
                if not self.closing:
                    self.state.fail("Power watcher ended before replay completion")

        self.thread = threading.Thread(target=receive, daemon=True)
        self.thread.start()
        try:
            if not self.state.ready.wait(timeout=5):
                raise PowerError("Power watcher did not report an initial power source")
            self.state.check()
            # Keep the CPU run awake on either power source; -s also prevents
            # maintenance sleep on AC. Do not wake or hold on the display. The
            # PID tie releases the assertion even if this runner is killed.
            self.awake = subprocess.Popen(
                ["/usr/bin/caffeinate", "-i", "-s", "-w", str(os.getpid())],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            self.check()
        except BaseException:
            self.__exit__(None, None, None)
            raise
        return self

    def check(self):
        self.state.check()
        if self.child.poll() is not None:
            raise PowerError("Power watcher exited during replay")
        if self.awake is not None and self.awake.poll() is not None:
            raise PowerError("Replay sleep assertion exited during replay")

    def __exit__(self, *_):
        self.closing = True
        stop_owned(self.child)
        stop_owned(self.awake)
        if self.thread:
            self.thread.join(timeout=3)


def run_with_power_log(command, *, power_log, timeout, check=True, **kwargs):
    """subprocess.run equivalent for file-logged replays, with bounded owned-child cleanup."""
    child = None
    with PowerMonitor(power_log) as power:
        try:
            child = subprocess.Popen(command, **kwargs)
            deadline = time.monotonic() + timeout
            while True:
                power.check()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise subprocess.TimeoutExpired(command, timeout)
                try:
                    result = child.wait(timeout=min(0.5, remaining))
                    break
                except subprocess.TimeoutExpired:
                    pass
            power.check()
            if check and result:
                raise subprocess.CalledProcessError(result, command)
            return subprocess.CompletedProcess(command, result)
        finally:
            # GUI replays can ignore TERM while processing recorded input; bound the grace
            # period and kill ONLY this owned process before its caller deletes the extraction.
            stop_owned(child)
