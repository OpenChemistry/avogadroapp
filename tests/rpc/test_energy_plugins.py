"""Energy-model plugin checks, run through pytest.

A thin wrapper over check_energy_plugins.py, which has the checks and a
command line of its own. Skipped unless AVOGADRO_ENERGY_MODELS names the
models (comma separated), so the normal suite and CI need no ML plugins.
AVOGADRO_ENERGY_PLUGIN_DIRS (os.pathsep separated) supplies the plugin
directories whose pyproject support.* keys become expectations.

    AVOGADRO_ENERGY_MODELS=Egret-1,Egret-1e \
      python -m pytest tests/rpc/test_energy_plugins.py --avogadro Avogadro2.app
"""

import os

import pytest

import check_energy_plugins as checks

MODELS = [m.strip() for m in os.environ.get("AVOGADRO_ENERGY_MODELS", "").split(",")
          if m.strip()]
PLUGIN_DIRS = [d for d in os.environ.get("AVOGADRO_ENERGY_PLUGIN_DIRS", "").split(os.pathsep) if d]

pytestmark = pytest.mark.skipif(
    not MODELS, reason="set AVOGADRO_ENERGY_MODELS to the models to check"
)


@pytest.fixture(scope="module")
def expectations():
    return checks.read_expectations(PLUGIN_DIRS)


@pytest.mark.parametrize("model", MODELS or ["none"])
def test_energy_model(model, avogadro_exe, app_log_dir, reproducer_dir, expectations):
    results = checks.run_model(
        avogadro_exe, model, expectations.get(model), checks.SILICON,
        app_log_dir, reproducer_dir,
    )
    failures = ["%s: %s" % (name, outcome.text)
                for name, outcome in results.items() if outcome.status == checks.FAIL]
    assert not failures, "; ".join(failures)
