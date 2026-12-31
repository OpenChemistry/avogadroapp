#!/usr/bin/env python3
"""
Check the energy models of Avogadro plugins inside the real application.

Launches Avogadro for every model (so each first energy call is a cold start),
talks to it over JSON-RPC with the helpers in harness.py, and checks that the
model is offered, gives finite energies, optimizes, handles a crystal if it is
periodic, and handles an anion if it is charge-aware.

    python tests/rpc/check_energy_plugins.py --app /path/to/Avogadro2.app
    python tests/rpc/check_energy_plugins.py --app ... --model Egret-1 \
        --plugin-dir ~/Devel/plugins/avogadro-egret --json out.json

The plugins must already be registered with the application (the real
settings are used, not --disable-settings): install them once from a normal
Avogadro session. The exit status is 0 only if every check passes.

Standard library plus harness.py (which needs pytest) only.
"""

import argparse
import json
import math
import os
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import harness  # noqa: E402

try:
    import tomllib
except ImportError:  # Python < 3.11: no pyproject expectations
    tomllib = None

# The plugin start-up budget of the application: a first call that takes
# longer than this cannot succeed, and one over WARN_SECONDS is worth a look.
STARTUP_BUDGET = 60.0
WARN_SECONDS = 30.0
REGISTER_WAIT = 60.0  # how long to wait for plugin models to be registered

# The force fields Avogadro has without any plugin. (Asking a launch with
# --disable-settings instead would discard the user's real settings.)
BUILTIN_MODELS = {"GAFF", "MMFF94", "MMFF94s", "UFF", "LJ", "Ghemical", "EEQ"}

PASS, FAIL, WARN, NA = "ok", "FAIL", "warn", "n/a"


# ---------------------------------------------------------------------------
# Molecules
# ---------------------------------------------------------------------------
def _cjson(numbers, coords, charge=0, spin=1, cell=None, fractional=None):
    doc = {
        "chemicalJson": 1,
        "name": "check",
        "atoms": {
            "elements": {"number": numbers},
            "coords": {"3d": [c for xyz in coords for c in xyz]},
        },
        "properties": {"totalCharge": charge, "totalSpinMultiplicity": spin},
    }
    if cell:
        doc["unitCell"] = {"a": cell, "b": cell, "c": cell,
                           "alpha": 90.0, "beta": 90.0, "gamma": 90.0}
        doc["atoms"]["coords"]["3dFractional"] = [
            c for xyz in fractional for c in xyz
        ]
    return json.dumps(doc)


WATER = _cjson([8, 1, 1], [[0, 0, 0.117], [0, 0.757, -0.469], [0, -0.757, -0.469]])
# The same molecule with one stretched bond and a wrong angle.
WATER_DISTORTED = _cjson(
    [8, 1, 1], [[0, 0, 0.117], [0, 0.95, -0.55], [0.3, -0.65, -0.35]]
)
HYDROXIDE = _cjson([8, 1], [[0, 0, 0], [0, 0, 0.97]], charge=-1)

_SI_FRAC = [
    [0, 0, 0], [0.5, 0.5, 0], [0.5, 0, 0.5], [0, 0.5, 0.5],
    [0.25, 0.25, 0.25], [0.75, 0.75, 0.25], [0.75, 0.25, 0.75], [0.25, 0.75, 0.75],
]
_SI_A = 5.431
# Diamond-cubic silicon, conventional cell: eight atoms, closed shell.
SILICON = _cjson(
    [14] * 8,
    [[x * _SI_A for x in site] for site in _SI_FRAC],
    cell=_SI_A,
    fractional=_SI_FRAC,
)


# ---------------------------------------------------------------------------
# pyproject expectations (optional)
# ---------------------------------------------------------------------------
def default_plugin_root():
    """Where Avogadro keeps user-installed plugins."""
    if sys.platform == "darwin":
        base = Path.home() / "Library" / "Application Support"
    elif os.name == "nt":
        base = Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData" / "Local"))
    else:
        base = Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local" / "share"))
    return base / "OpenChemistry" / "Avogadro" / "plugins"


def parse_elements(text):
    """The atomic numbers in a support.elements string such as "1, 6-9"
    (empty set when absent, meaning no restriction is known)."""
    numbers = set()
    for part in str(text).replace(" ", "").split(","):
        if "-" in part:
            low, _, high = part.partition("-")
            if low.isdigit() and high.isdigit():
                numbers.update(range(int(low), int(high) + 1))
        elif part.isdigit():
            numbers.add(int(part))
    return numbers


def read_expectations(plugin_dirs):
    """{identifier: {"unit-cell": bool, "ions": bool, "plugin": name}} from
    each plugin's [[tool.avogadro.energy-models]] support.* keys."""
    found = {}
    if tomllib is None and plugin_dirs:
        raise SystemExit("reading pyproject.toml needs Python 3.11 or newer "
                         "(tomllib); use --model instead")
    for directory in plugin_dirs:
        toml = Path(directory) / "pyproject.toml"
        if not toml.is_file():
            raise SystemExit("no pyproject.toml in %s" % directory)
        with open(toml, "rb") as handle:
            data = tomllib.load(handle)
        models = data.get("tool", {}).get("avogadro", {}).get("energy-models", [])
        for model in models:
            support = model.get("support", {})
            found[model["identifier"]] = {
                "elements": parse_elements(support.get("elements", "")),
                "unit-cell": bool(support.get("unit-cell", False)),
                "ions": bool(support.get("ions", False)),
                "plugin": data.get("project", {}).get("name", Path(directory).name),
            }
    return found


# ---------------------------------------------------------------------------
# The checks
# ---------------------------------------------------------------------------
def finite(value):
    return isinstance(value, (int, float)) and math.isfinite(value)


class Outcome:
    """One check's verdict: status, a short text for the table, details."""

    def __init__(self, status, text="", seconds=None):
        self.status, self.text, self.seconds = status, text, seconds

    def as_dict(self):
        return {"status": self.status, "text": self.text, "seconds": self.seconds}


def timed(session, method, params=None, timeout=120):
    """(seconds, data, error message): a waited command, never raising for an
    error reply (a dead or blocked app still fails through the session)."""
    started = time.monotonic()
    try:
        data = session.data(method, params, timeout=timeout)
        error = None
    except harness.RPCError as exc:
        data, error = {}, "%s (code %s)" % (exc.message.strip(), exc.code)
    return time.monotonic() - started, data, error


def offered_ids(session):
    return list(session.data("listForceFields", timeout=60).get("names", []))


def load(session, cjson):
    session.load(cjson, format="cjson")


def wait_until_offered(session, model):
    """The app registers its plugins before RPC answers, so a model is normally
    there at once; the wait is only a margin."""
    deadline = time.monotonic() + REGISTER_WAIT
    while True:
        load(session, WATER)
        if model in offered_ids(session):
            return True
        if time.monotonic() > deadline:
            return False
        time.sleep(1)


def check_model(session, model, expect, crystal_cjson):
    """Run every check on one model in a freshly started app. Returns
    {check name: Outcome}."""
    crystal_elements = set(json.loads(crystal_cjson)["atoms"]["elements"]["number"])
    results = {}
    run = {"method": model}

    # 1. Offered for a molecule it supports.
    if not wait_until_offered(session, model):
        results["offered"] = Outcome(
            FAIL, "not listed by listForceFields within %d s" % REGISTER_WAIT
        )
        return results
    results["offered"] = Outcome(PASS, "yes")

    # 2. First energy from a fresh start.
    seconds, data, error = timed(session, "energy", run, timeout=STARTUP_BUDGET * 2)
    energy = data.get("energy")
    if error or not finite(energy):
        hint = ""
        if seconds >= STARTUP_BUDGET - 5:
            hint = (" (took %.0f s: does this Avogadro have the plugin startup "
                    "budget?)" % seconds)
        results["first"] = Outcome(FAIL, (error or "energy %r" % energy) + hint, seconds)
        return results  # nothing else can work
    status = WARN if seconds > WARN_SECONDS else PASS
    if seconds > STARTUP_BUDGET:
        status = FAIL
    results["first"] = Outcome(status, "%.1f" % energy, seconds)

    # 3. Second energy: finite, consistent, not slower than the budget.
    seconds2, data, error = timed(session, "energy", run)
    again = data.get("energy")
    if error or not finite(again):
        results["second"] = Outcome(FAIL, error or "energy %r" % again, seconds2)
    elif abs(again - energy) > 1e-6 * max(1.0, abs(energy)):
        results["second"] = Outcome(
            FAIL, "differs from the first call: %r vs %r" % (again, energy), seconds2
        )
    else:
        results["second"] = Outcome(
            PASS if seconds2 <= WARN_SECONDS else WARN, "same", seconds2
        )

    # 4. Optimization of a distorted molecule lowers the energy.
    load(session, WATER_DISTORTED)
    _, data, error = timed(session, "energy", run)
    before = data.get("energy")
    seconds3, data, error = timed(
        session, "optimize", dict(run, steps=300), timeout=300
    )
    after = data.get("energy")
    if error or not finite(after) or not finite(before):
        results["optimize"] = Outcome(
            FAIL, error or "energy %r -> %r" % (before, after), seconds3
        )
    elif after >= before:
        results["optimize"] = Outcome(
            FAIL, "energy did not drop: %.2f -> %.2f" % (before, after), seconds3
        )
    else:
        results["optimize"] = Outcome(
            PASS,
            "%.2f -> %.2f in %s steps%s"
            % (before, after, data.get("steps", "?"),
               "" if data.get("converged") else " (not converged)"),
            seconds3,
        )

    # 5. Crystal. Which models are periodic is what the app offers for the
    # crystal; pyproject, when given, says what it must offer.
    load(session, crystal_cjson)
    on_crystal = model in offered_ids(session)
    must = expect.get("unit-cell") if expect else None
    elements = expect.get("elements") if expect else None
    if elements and crystal_elements - elements:
        if on_crystal:
            results["crystal"] = Outcome(
                FAIL, "offered for a crystal with elements not in support.elements"
            )
        else:
            results["crystal"] = Outcome(
                NA, "crystal has elements the model does not support"
            )
    elif not on_crystal:
        if must:
            results["crystal"] = Outcome(
                FAIL, "support.unit-cell is true but the model is not offered"
            )
        else:
            results["crystal"] = Outcome(NA, "not offered (not periodic)")
    else:
        if must is False:
            results["crystal"] = Outcome(
                FAIL, "offered for a crystal but support.unit-cell is false"
            )
        else:
            seconds4, data, error = timed(session, "energy", run, timeout=300)
            value = data.get("energy")
            if error or not finite(value):
                results["crystal"] = Outcome(
                    FAIL, error or "energy %r" % value, seconds4
                )
            else:
                results["crystal"] = Outcome(PASS, "%.1f" % value, seconds4)

    # 6. Anion. Charge-aware models are offered and work; the others must be
    # absent and must refuse an explicit request.
    load(session, HYDROXIDE)
    on_anion = model in offered_ids(session)
    ions = expect.get("ions") if expect else None
    if on_anion:
        if ions is False:
            results["anion"] = Outcome(
                FAIL, "offered for an anion but support.ions is false"
            )
        else:
            seconds5, data, error = timed(session, "energy", run, timeout=300)
            value = data.get("energy")
            if error or not finite(value):
                results["anion"] = Outcome(FAIL, error or "energy %r" % value, seconds5)
            else:
                results["anion"] = Outcome(PASS, "offered, %.1f" % value, seconds5)
    else:
        if ions:
            results["anion"] = Outcome(
                FAIL, "support.ions is true but the model is not offered"
            )
        else:
            _, data, error = timed(session, "energy", run, timeout=60)
            if error is None:
                results["anion"] = Outcome(
                    FAIL, "not listed, yet an explicit request was accepted"
                )
            else:
                results["anion"] = Outcome(PASS, "not offered, refused")
    return results


def discover_models(app_exe, log_dir, reproducer_dir):
    """Every model a plugin-enabled app lists for water, minus built-ins."""
    app = harness.AvogadroApp(app_exe, log_dir)
    app.launch_args = [a for a in app.launch_args if a != "--disable-settings"]
    try:
        app.start()  # the plugins are registered before RPC answers
        session = harness.Session(app, "discover-models", reproducer_dir)
        try:
            load(session, WATER)
            return [m for m in offered_ids(session) if m not in BUILTIN_MODELS]
        finally:
            session.close()
    finally:
        app.stop()


def run_model(app_exe, model, expect, crystal_cjson, log_dir, reproducer_dir):
    """Launch a fresh app (with the user's settings, so plugins are
    registered), check one model, stop the app."""
    app = harness.AvogadroApp(app_exe, log_dir)
    app.launch_args = [a for a in app.launch_args if a != "--disable-settings"]
    try:
        app.start()
        session = harness.Session(app, "energy-check-%s" % model, reproducer_dir,
                                  call_timeout=400)
    except BaseException as exc:  # noqa: BLE001 (AppStartError, Failed)
        app.stop()
        if isinstance(exc, KeyboardInterrupt):
            raise
        return {"offered": Outcome(FAIL, "app did not start: %s" % exc)}
    try:
        return check_model(session, model, expect, crystal_cjson)
    except KeyboardInterrupt:
        raise
    except BaseException as exc:  # noqa: BLE001 (pytest's Failed is not Exception)
        return {"error": Outcome(FAIL, str(exc).splitlines()[0] if str(exc) else repr(exc))}
    finally:
        try:
            session.close()
        finally:
            app.stop()


# ---------------------------------------------------------------------------
# Reporting and the command line
# ---------------------------------------------------------------------------
COLUMNS = ["offered", "first", "second", "optimize", "crystal", "anion"]


def cell(outcome):
    if outcome is None:
        return "-"
    text = "%s %s" % (outcome.status, outcome.text)
    if outcome.seconds is not None:
        text += " [%.1f s]" % outcome.seconds
    return text


def passed(results):
    return all(o.status != FAIL for o in results.values()) and "offered" in results


def print_table(all_results):
    for model, results in all_results.items():
        print("%s  %s" % (model, "PASS" if passed(results) else "FAIL"))
        for column in COLUMNS + [k for k in results if k not in COLUMNS]:
            if column in results:
                print("    %-9s %s" % (column, cell(results[column])))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--app", required=True, help="Avogadro2 binary or .app")
    parser.add_argument("--model", action="append", default=[],
                        help="energy model identifier (repeatable)")
    parser.add_argument("--plugin", action="append", default=[],
                        help="plugin name in the user's plugin directory; "
                        "checks all its models (repeatable)")
    parser.add_argument("--plugin-dir", action="append", default=[],
                        help="plugin package directory; its pyproject "
                        "support.* keys become expectations (repeatable)")
    parser.add_argument("--crystal", help="CJSON file with a periodic molecule "
                        "(default: built-in silicon)")
    parser.add_argument("--json", help="write the results here")
    args = parser.parse_args(argv)

    try:
        app_exe = harness.resolve_executable(args.app)
    except harness.ConfigError as exc:
        parser.error(str(exc))
    crystal = Path(args.crystal).read_text() if args.crystal else SILICON

    plugin_dirs = list(args.plugin_dir)
    plugin_dirs += [str(default_plugin_root() / name) for name in args.plugin]
    expectations = read_expectations(plugin_dirs)

    work = Path(tempfile.mkdtemp(prefix="avogadro-energy-check-"))
    log_dir = work / "logs"
    log_dir.mkdir()
    reproducer_dir = work / "reproducers"

    models = list(args.model)
    if args.plugin or args.plugin_dir:
        models += [m for m in expectations if m not in models]
        if not models:
            print("The given plugins have no energy models.", file=sys.stderr)
            return 1
    if not models:
        models = discover_models(app_exe, log_dir, reproducer_dir)
        if not models:
            print("No plugin energy models are listed. Are the plugins "
                  "registered with this Avogadro?", file=sys.stderr)
            return 1

    all_results = {}
    for model in models:
        print("checking %s ..." % model, file=sys.stderr, flush=True)
        all_results[model] = run_model(
            app_exe, model, expectations.get(model), crystal, log_dir, reproducer_dir
        )
    print_table(all_results)
    if args.json:
        with open(args.json, "w") as handle:
            json.dump(
                {m: {k: o.as_dict() for k, o in r.items()}
                 for m, r in all_results.items()},
                handle, indent=2,
            )
    print("logs: %s" % log_dir)
    return 0 if all(passed(r) for r in all_results.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
