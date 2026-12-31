"""Requests made the instant RPC answers must not race application startup, and
files on the command line must open however long the plugins take."""

import os
import time

import pytest

import harness
from test_builtins import export_after_save

# The smallest CIF that Open Babel reads: one atom in a P 1 cell.
CIF = """data_first_request
_cell_length_a 5
_cell_length_b 5
_cell_length_c 5
_cell_angle_alpha 90
_cell_angle_beta 90
_cell_angle_gamma 90
_symmetry_space_group_name_H-M 'P 1'
loop_
_atom_site_label
_atom_site_fract_x
_atom_site_fract_y
_atom_site_fract_z
C1 0 0 0
"""


def test_open_cif_as_first_request(launch, tmp_path):
    """Open Babel's formats register in the background after the window
    answers RPC; file requests are held until they have (app #892), so a CIF
    opened as the very first request succeeds rather than failing with "No file
    format available"."""
    path = tmp_path / "first.cif"
    path.write_text(CIF)
    app = launch()  # a fresh app: nothing has warmed up the readers
    app.call("openFile", {"fileName": str(path)})
    assert app.info()["atomCount"] >= 1


@pytest.fixture
def stuck_obabel(tmp_path, monkeypatch):
    """An Open Babel that never answers the format query, so the application
    has to give up on it (after 10 s) before it settles the file formats."""
    if os.name == "nt":
        pytest.skip("uses a shell script and a named pipe")
    script = tmp_path / "obabel"
    script.write_text("#!/bin/sh\nexec sleep 60\n")
    script.chmod(0o755)
    monkeypatch.setenv("AVO_OBABEL_EXECUTABLE", str(script))


def test_launch_files_open_without_open_babel(launch, stuck_obabel, butane, tmp_path):
    """The built-in readers open what they can, and a file that none of them
    reads does not hold up the ones behind it."""
    unknown = tmp_path / "unknown.notaformat"
    unknown.write_text("nothing reads this")
    app = launch(str(unknown), str(butane))
    molecules = app.wait_for(lambda m: len(m) >= 1, "butane to open")
    assert [entry["formula"] for entry in molecules] == ["C4H10"]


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
                time.sleep(harness.POLL_INTERVAL)
    finally:
        os.close(fd)
    return data.decode()


@pytest.mark.parametrize("blank", [True, False], ids=["blank", "edited"])
def test_open_file_while_saving(launch, stuck_obabel, butane, tmp_path, blank):
    """A file that opens while a save is running leaves the save alone. The
    save writes to a named pipe, so it lasts until the test reads the pipe. The
    export is held until the file formats settle, which is also when the file
    on the command line opens."""
    pipe = tmp_path / "saved.xyz"
    os.mkfifo(pipe)
    app = launch(str(butane))
    app.call("newMolecule")
    if not blank:
        app.data("addAtom", {"element": 6, "position": [0.0, 0.0, 0.0]})
    app.call("exportFile", {"fileName": str(pipe)})
    app.wait_for(lambda m: any(e["formula"] == "C4H10" for e in m), "butane to open")
    # The document being saved is still open, even an untouched blank one.
    assert len(app.molecules()) == 2

    assert read_pipe(pipe).split()[0] == ("0" if blank else "1")
    # The writer is done with: another save can start.
    second = tmp_path / "second.xyz"
    export_after_save(app, second)
    assert second.read_text().split()[0] == "14"
