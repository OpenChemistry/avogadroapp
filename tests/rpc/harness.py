"""
Process and JSON-RPC session helpers for the end-to-end Avogadro tests.

AvogadroApp launches the real application; Session talks to it and, after
every single request, checks that the application is still alive and
responsive. A death or a hang is turned into a test failure plus a
reproducer file holding every request sent so far.
"""

import importlib
import itertools
import json
import os
import re
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time
import types
from pathlib import Path

import pytest

TESTS_DIR = Path(__file__).resolve().parent
APP_ROOT = TESTS_DIR.parents[1]  # the avogadroapp checkout

PING_TIMEOUT = 5.0
CALL_TIMEOUT = 60.0
STARTUP_TIMEOUT = 60.0
POLL_INTERVAL = 0.05  # between attempts of every "wait until" loop
WAIT_TIMEOUT = 30.0  # Session.wait_for()

# After --rpc-name <name>. --testing must never be passed: the parser rejects it.
LAUNCH_ARGS = ["--skip-autosave", "--disable-settings"]

# The error code connect.py has no name for: the request could not be carried out.
REQUEST_FAILED = -1


# --------------------------------------------------------------------------
# The client library. It lives in avogadrolibs; we import it, never copy it.
# --------------------------------------------------------------------------
def _load_client():
    try:
        return importlib.import_module("avogadro.connect")
    except ImportError:
        pass

    # No usable installed package (a source checkout has no compiled
    # extensions, and avogadro/__init__.py imports them eagerly). connect.py
    # only needs the standard library, so load it through a stand-in package.
    python_dir = Path(
        os.environ.get("AVOGADRO_PYTHON_DIR")
        or APP_ROOT.parent / "avogadrolibs" / "python"
    )
    package_dir = python_dir / "avogadro"
    if not (package_dir / "connect.py").is_file():
        raise RuntimeError(
            "Cannot import avogadro.connect: install the avogadro package or "
            "set AVOGADRO_PYTHON_DIR to avogadrolibs/python (looked in %s)"
            % package_dir
        )
    for name in [n for n in sys.modules if n == "avogadro" or n.startswith("avogadro.")]:
        del sys.modules[name]
    stub = types.ModuleType("avogadro")
    stub.__path__ = [str(package_dir)]
    sys.modules["avogadro"] = stub
    return importlib.import_module("avogadro.connect")


client_module = _load_client()
RPCError = client_module.RPCError
connect = client_module.connect
result_data = client_module.result_data


# --------------------------------------------------------------------------
# Test corpus locations
# --------------------------------------------------------------------------
def _env_dir(variable, default):
    return Path(os.environ.get(variable) or default)


def corpus_roots():
    """Map of root name -> directory to sweep; roots that do not exist are
    omitted."""
    data_root = _env_dir("AVOGADRO_DATA_ROOT", APP_ROOT.parent / "avogadrodata")
    roots = {
        "avogadrodata": data_root / "data",
        "molecules": _env_dir("AVOGADRO_MOLECULES_DIR", APP_ROOT.parent / "molecules"),
        "crystals": _env_dir("AVOGADRO_CRYSTALS_DIR", APP_ROOT.parent / "crystals"),
    }
    return {name: path for name, path in roots.items() if path.is_dir()}


SKIP_EXTENSIONS = {".png", ".svg", ".md", ".sh", ".py", ".csv", ".txt"}


def corpus_files():
    """List of (root name, root directory, file) for every candidate file."""
    found = []
    for name, root in corpus_roots().items():
        for path in sorted(root.rglob("*")):
            relative = path.relative_to(root)
            if not path.is_file() or any(p.startswith(".") for p in relative.parts):
                continue
            stem = path.name.upper()
            if path.suffix.lower() in SKIP_EXTENSIONS:
                continue
            if stem == "LICENSE" or stem.startswith("README"):
                continue
            found.append((name, root, path))
    return found


# --------------------------------------------------------------------------
# Launching the application
# --------------------------------------------------------------------------
class ConfigError(Exception):
    """The configured executable cannot be used."""


class AppStartError(Exception):
    """The application did not come up."""


def wait_for_rpc(name, timeout=STARTUP_TIMEOUT, alive=None):
    """Wait until the application listening on socket `name` has its window
    (moleculeInfo fails until it does) and return its version reply.

    `alive`, if given, is called between attempts; the wait fails at once when
    it returns False (the process died). Raises AppStartError on either."""
    deadline = time.monotonic() + timeout
    while True:
        if alive is not None and not alive():
            raise AppStartError("Avogadro exited during startup")
        try:
            with connect(name, timeout=5) as client:
                version = client.version()
                client.molecule_info()
            return version
        except (ConnectionError, OSError, RPCError):
            if time.monotonic() > deadline:
                raise AppStartError(
                    "Avogadro did not accept RPC connections within %d s" % timeout
                )
            time.sleep(POLL_INTERVAL)


def resolve_executable(path):
    """Accept the binary itself or a macOS .app bundle."""
    path = Path(path).expanduser()
    if path.is_dir() and path.suffix == ".app":
        macos = path / "Contents" / "MacOS"
        preferred = macos / "Avogadro2"
        if preferred.is_file():
            return preferred
        candidates = sorted(p for p in macos.glob("*") if p.is_file())
        if candidates:
            return candidates[0]
        raise ConfigError("No executable found inside %s" % path)
    if not path.is_file():
        raise ConfigError("Avogadro executable not found: %s" % path)
    if not os.access(path, os.X_OK):
        raise ConfigError("Avogadro executable is not executable: %s" % path)
    return path


def signal_name(returncode):
    if returncode is not None and returncode < 0:
        try:
            return signal.Signals(-returncode).name
        except ValueError:
            return "signal %d" % -returncode
    return None


def tail(path, lines=80):
    try:
        with open(path, "r", errors="replace") as handle:
            return handle.read().splitlines()[-lines:]
    except OSError:
        return []


class AvogadroApp:
    """One launched Avogadro process.

    The wait loop never trusts a connection alone: if the process exits
    while we are waiting, we fail immediately with the log tail.
    """

    _counter = itertools.count(1)

    def __init__(self, executable, log_dir):
        self.executable = resolve_executable(executable)
        self.log_dir = Path(log_dir)
        self.process = None
        self.name = None
        self.log_path = None
        self.version = None
        self.args = []
        self.extra_args = []  # appended to the launch line (see start())
        # Options after --rpc-name. A script that needs the user's real
        # settings (registered plugins) removes --disable-settings here.
        self.launch_args = list(LAUNCH_ARGS)
        self.tests = []  # node ids run since the last launch
        # Set when a call never returned although the process lives (a modal
        # dialog, a hang): the app cannot be trusted for the next test.
        self.tainted = False
        # Called with this app after every (re)launch, once RPC answers.
        self.on_ready = None

    def start(self, timeout=STARTUP_TIMEOUT, extra_args=None):
        """Launch the application. extra_args (for example a file to open)
        are appended to the standard launch line and kept for restart()."""
        if extra_args is not None:
            self.extra_args = list(extra_args)
        self.name = "avotest-%d-%d" % (os.getpid(), next(self._counter))
        socket_path = socket_file(self.name)
        if socket_path is not None and socket_path.exists():
            socket_path.unlink()
        self.log_path = self.log_dir / (self.name + ".log")
        self.args = ["--rpc-name", self.name] + self.launch_args + self.extra_args
        self.tests = []
        self.tainted = False
        with open(self.log_path, "wb") as log:
            self.process = subprocess.Popen(
                [str(self.executable)] + self.args,
                stdout=log,
                stderr=subprocess.STDOUT,
                stdin=subprocess.DEVNULL,
            )

        try:
            self.version = wait_for_rpc(self.name, timeout, alive=self.alive)
        except AppStartError as exc:
            returncode = self.process.poll()
            self.stop()
            raise AppStartError(
                "%s%s\n%s"
                % (
                    exc,
                    "" if returncode is None else " (return code %s)" % returncode,
                    "\n".join(tail(self.log_path, 40)),
                )
            )
        if self.on_ready is not None:
            try:
                self.on_ready(self)
            except BaseException:
                self.stop()
                raise

    def alive(self):
        return self.process is not None and self.process.poll() is None

    def healthy(self):
        """Alive, answering, and not left in a state a test cannot trust."""
        return self.alive() and not self.tainted and probe(self.name)[0]

    def stop(self):
        process = self.process
        if process is not None and process.poll() is None:
            process.terminate()
            try:
                process.wait(5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        if self.name:
            path = socket_file(self.name)
            if path is not None:
                try:
                    path.unlink()
                except OSError:
                    pass

    def restart(self):
        self.stop()
        self.start()


def socket_file(name):
    """Where the app's RPC socket file lives (None on Windows, a pipe).

    Mirrors LocalSocketConnectionListener::resolveServerName: macOS keeps the
    socket in the per-user temporary directory; other Unix systems use
    $XDG_RUNTIME_DIR, else <tmp>/avogadro-<uid>.
    """
    if os.name == "nt":
        return None
    if os.path.isabs(name):
        return Path(name)
    if sys.platform != "darwin":
        runtime = os.environ.get("XDG_RUNTIME_DIR")
        if runtime and os.path.isabs(runtime):
            info = os.lstat(runtime) if os.path.lexists(runtime) else None
            if (
                info is not None
                and stat.S_ISDIR(info.st_mode)
                and info.st_uid == os.getuid()
                and not info.st_mode & 0o077
            ):
                return Path(runtime) / name
        return Path(tempfile.gettempdir()) / ("avogadro-%d" % os.getuid()) / name
    return Path(tempfile.gettempdir()) / name


def probe(name, timeout=PING_TIMEOUT):
    """The per-step liveness check: (answers ping, open modal dialog or None).

    Both questions share one fresh connection, so the dialog check costs one
    extra call per step. The dialog is activeDialog's {title, className}. A
    modal dialog's nested event loop keeps both answerable, which is why a
    request that opened a dialog can be told apart from a hang.
    """
    try:
        with connect(name, timeout=timeout) as client:
            if not client.ping():
                return False, None
            try:
                reply = client.send("activeDialog")["result"]
            except RPCError:
                return True, None  # an app without activeDialog
            if reply.get("open"):
                return True, {
                    "title": reply.get("title", ""),
                    "className": reply.get("className", ""),
                }
            return True, None
    except (ConnectionError, OSError):
        return False, None


# --------------------------------------------------------------------------
# Talking to it
# --------------------------------------------------------------------------
def summarize(value, limit=160):
    """Shorten long strings (cjson, base64 PNGs) so a step list stays readable."""
    if isinstance(value, str):
        if len(value) > limit:
            return value[:limit] + "...(%d chars)" % len(value)
        return value
    if isinstance(value, dict):
        return {key: summarize(item, limit) for key, item in value.items()}
    if isinstance(value, list):
        if len(value) > 20:
            return [summarize(i, limit) for i in value[:20]] + ["...(%d items)" % len(value)]
        return [summarize(item, limit) for item in value]
    return value


def ignorable_dialog(dialog):
    """A modal that is not a stuck prompt. The progress dialog shown while a
    file reads in the background (the command line, File > Open) is modal for
    as long as the read lasts and goes away by itself."""
    return dialog.get("className") == "QProgressDialog"


class Session:
    """A client connection that records every step and polices liveness."""

    def __init__(self, app, nodeid, reproducer_dir, call_timeout=CALL_TIMEOUT):
        self.app = app
        self.nodeid = nodeid
        self.reproducer_dir = Path(reproducer_dir)
        self.call_timeout = call_timeout
        self.steps = []
        self.client = connect(app.name, timeout=call_timeout)
        app.tests = (app.tests + [nodeid])[-50:]

    def close(self):
        self.client.close()

    # -- requests --------------------------------------------------------
    def call(self, method, params=None, wait=False, timeout=None):
        """Send one request; return its result or raise RPCError."""
        result, error = self._run(method, params, wait, timeout)
        if error is not None:
            raise error
        return result

    def expect_error(self, method, params=None, code=None, wait=False, timeout=None):
        """Send a request that must be answered with an error; return it."""
        result, error = self._run(method, params, wait, timeout)
        if error is None:
            raise AssertionError(
                "%s %s: expected an error, got %s"
                % (method, params or {}, summarize(result))
            )
        if code is not None and error.code != code:
            raise AssertionError(
                "%s: expected error code %s, got %s (%s)"
                % (method, code, error.code, error.message)
            )
        return error

    # -- conveniences ----------------------------------------------------
    def info(self):
        return self.call("moleculeInfo")

    def load(self, content, format="xyz"):
        return self.call("loadMolecule", {"content": content, "format": format})

    def molecules(self):
        """The open molecules, as listMolecules reports them."""
        return self.call("listMolecules")

    def wait_for(self, predicate, what):
        """Poll listMolecules until predicate(result) is true; fail after
        WAIT_TIMEOUT seconds. For things that happen on the app's own time,
        such as a file named on the command line."""
        deadline = time.monotonic() + WAIT_TIMEOUT
        while True:
            result = self.molecules()
            if predicate(result):
                return result
            if time.monotonic() > deadline:
                raise AssertionError(
                    "%s did not happen within %d s; last listMolecules: %s"
                    % (what, WAIT_TIMEOUT, summarize(result))
                )
            time.sleep(POLL_INTERVAL)

    def start_export(self, path, wait=True):
        """Request an export and return once Avogadro has it, whether it is
        running or held until the file formats settle. The returned function
        waits for the reply (with `wait`, for the export to end) and returns
        it. The export has a connection of its own, so the test can make other
        calls meanwhile. Only a held export may leave out `wait`."""
        params = {"fileName": str(path)}
        self.steps.append({"method": "exportFile", "params": params, "wait": wait})
        params = {**params, "wait": wait}
        request = {"jsonrpc": "2.0", "id": 0, "method": "exportFile", "params": params}
        client = connect(self.app.name, timeout=WAIT_TIMEOUT)
        client._write(json.dumps(request).encode("utf-8"))
        # Requests on a connection are taken in order, and a ping is never held.
        assert client.ping(), "the export was answered early, or Avogadro is not answering"

        def finish():
            with client:
                return client._read()

        return finish

    def export_after_save(self, path):
        """Export to `path` as soon as the save that is still running ends;
        until then Avogadro refuses to start another."""
        deadline = time.monotonic() + WAIT_TIMEOUT
        while True:
            try:
                return self.call("exportFile", {"fileName": str(path)}, wait=True, timeout=15)
            except RPCError as error:
                if "Could not start" not in error.message or time.monotonic() > deadline:
                    raise
            time.sleep(POLL_INTERVAL)

    def data(self, method, params=None, timeout=None):
        """Run a waited command and return its data dict."""
        reply = self.call(method, params, wait=True, timeout=timeout)
        return result_data({"result": reply})

    def reset(self):
        """Bring the app back to its startup document: close every open
        molecule, discarding changes, highest index first (closing the last
        one leaves a new blank molecule). Returns True if that leaves exactly
        one molecule with no atoms and no unsaved changes. The steps it takes
        are not part of the test, so they are not recorded."""
        for entry in reversed(self.molecules()):
            self.call("closeMolecule", {"index": entry["index"], "discard": True}, wait=True)
        molecules = self.molecules()
        self.steps.clear()
        return (
            len(molecules) == 1
            and molecules[0]["atomCount"] == 0
            and not molecules[0]["modified"]
        )

    # -- internals -------------------------------------------------------
    def _run(self, method, params, wait, timeout):
        step = {"method": method, "params": params or {}, "wait": wait}
        if timeout is not None:
            step["timeout"] = timeout
        result = error = transport = None
        started = time.monotonic()
        try:
            if timeout is not None and not wait:
                self.client._set_socket_timeout(timeout)
            result = self.client.send(method, params, wait=wait, timeout=timeout)["result"]
            step["outcome"] = {"result": summarize(result)}
        except RPCError as exc:
            error = exc
            step["outcome"] = {"error": {"code": exc.code, "message": exc.message}}
        except (OSError, ValueError) as exc:  # timeout, closed socket, bad JSON
            transport = exc
            step["outcome"] = {"transport_error": repr(exc)}
        finally:
            if timeout is not None and not wait:
                self.client._set_socket_timeout(self.call_timeout)
        step["elapsed"] = round(time.monotonic() - started, 3)
        self.steps.append(step)
        self._police(transport)
        return result, error

    def _police(self, transport):
        """The liveness oracle, run after every step."""
        app = self.app
        kind = None
        dialog = None
        if isinstance(transport, ConnectionError):
            # The process may be a moment away from being reaped.
            try:
                app.process.wait(5)
            except subprocess.TimeoutExpired:
                pass
        if app.process.poll() is not None:
            kind = "exit"
        else:
            answers, dialog = probe(app.name)
            if not answers:
                kind = "hang"
            elif dialog is not None and not ignorable_dialog(dialog):
                # Nothing in a test may leave a modal dialog open, whether or
                # not the request that opened it ever got a reply.
                kind = "dialog"
            elif isinstance(transport, socket.timeout):
                # Alive and answering pings, but this request never got a
                # reply: a stuck command.
                kind = "blocked"
            elif transport is not None:
                kind = "transport"
        if kind is None:
            return

        app.tainted = True
        last = self.steps[-1]
        path = self._write_reproducer(kind, dialog if kind == "dialog" else None)
        detail = {
            "exit": "Avogadro died (%s)"
            % (
                signal_name(app.process.returncode)
                or "return code %s" % app.process.returncode
            ),
            "hang": "Avogadro stopped answering internalPing",
            "blocked": "the request got no reply although Avogadro still answers "
            "pings (a stuck command?)",
            "transport": "the connection failed: %r" % (transport,),
            "dialog": "a modal dialog is open: %r (%s)"
            % tuple((dialog or {}).get(k, "") for k in ("title", "className")),
        }[kind]
        pytest.fail(
            "%s after step %d: %s %s\nreproducer: %s\nlog: %s"
            % (
                detail,
                len(self.steps),
                last["method"],
                json.dumps(summarize(last["params"])),
                path,
                app.log_path,
            ),
            pytrace=False,
        )

    def _write_reproducer(self, kind, dialog=None):
        app = self.app
        self.reproducer_dir.mkdir(parents=True, exist_ok=True)
        safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", self.nodeid)[-120:]
        path = self.reproducer_dir / ("%s-%s.json" % (safe, time.strftime("%Y%m%dT%H%M%S")))
        returncode = app.process.poll()
        document = {
            "test": self.nodeid,
            "failure": kind,
            "returncode": returncode,
            "signal": signal_name(returncode),
            "app_version": app.version,
            "executable": str(app.executable),
            "launch_args": app.args,
            "tests_since_launch": app.tests,
            "steps": self.steps,
            "last_step": self.steps[-1],
            "log_tail": tail(app.log_path, 80),
        }
        if dialog is not None:
            document["dialog"] = dialog
        with open(path, "w") as handle:
            json.dump(document, handle, indent=2)
        return path


# --------------------------------------------------------------------------
# Small helpers shared by the tests
# --------------------------------------------------------------------------
PNG_MAGIC = b"\x89PNG\r\n\x1a\n"


def read_pipe(path, timeout=10.0):
    """Everything the application writes to the named pipe at `path`. Never
    blocks for good, even if the writer is gone."""
    data = b""
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    try:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                chunk = os.read(fd, 65536)
            except BlockingIOError:
                chunk = b""
            else:
                if not chunk and data:
                    break  # the writer closed its end
            data += chunk
            if not chunk:
                time.sleep(POLL_INTERVAL)
    finally:
        os.close(fd)
    return data.decode()


def png_size(data):
    """(width, height) from a PNG's IHDR chunk; asserts the magic number."""
    assert data[:8] == PNG_MAGIC, "not a PNG"
    return int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
