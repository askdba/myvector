import importlib.util
import json
import os

import pytest


def _load(name, *parts):
    path = os.path.join(os.path.dirname(__file__), '..', *parts)
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


upd = _load("update_performance_data", "scripts", "update-performance-data.py")

DATA_FILE = os.path.join(os.path.dirname(__file__), '..', 'docs', 'data', 'performance.json')


def _result(mysql, build, build_s, insert_qps, recall, ts="2026-12-29T22:35:29Z"):
    return {
        "git_ref": "v1.26.12.1", "mysql_version": mysql, "build_path": build,
        "timestamp": ts, "dataset": "synthetic",
        "workload_params": {"rows": 10000, "dim": 128},
        "metrics": {"index_build_time_s": build_s, "insert_qps": insert_qps,
                    "recall_at_10": recall},
    }


# The v1.26.12.1 results on the benchmarks branch (file names and the three
# figures the page shows), plus runs that must not be picked.
BRANCH = {
    "8.4/plugin/v1.26.12.1-20261229T223616.json": _result("8.4", "plugin", 3.6463589668273926, 3850.779078986847, 0.9799999999999998),
    # an older run of the same tag: the newest timestamp must win
    "8.4/plugin/v1.26.12.1-20261228T090000.json": _result("8.4", "plugin", 9.0, 1.0, 0.1),
    # an RC of the same version: must not match tag v1.26.12.1
    "8.4/plugin/v1.26.12.1-rc1-20261230T000000.json": _result("8.4", "plugin", 8.0, 2.0, 0.2),
    # another release whose name starts the same way: must not match either
    "8.4/plugin/v1.26.12-20261226T145658.json": _result("8.4", "plugin", 7.0, 3.0, 0.3),
    "8.4/component/v1.26.12.1-20261229T223624.json": _result("8.4", "component", 3.0938072204589844, 4341.084757831809, 0.9799999999999998),
    "9.7/component/v1.26.12.1-20261229T223623.json": _result("9.7", "component", 3.063852071762085, 4585.307374255639, 0.9799999999999998),
    # v1.26.12.1 was benchmarked on MySQL 26.7: it has no 26.10 result
    "26.7/component/v1.26.12.1-20261229T223606.json": _result("26.7", "component", 1.9134185314178467, 6773.30156108925, 0.9799999999999998),
}


def _reader(branch=None):
    branch = BRANCH if branch is None else branch
    return (lambda: sorted(branch)), (lambda path: json.dumps(branch[path]))


def test_release_block_matches_the_published_data():
    list_files, read_file = _reader()
    block = upd.release_block("v1.26.12.1", list_files, read_file)
    with open(DATA_FILE, encoding="utf-8") as f:
        assert block == json.load(f)["release"]


def test_release_ignores_older_runs_and_release_candidates():
    list_files, read_file = _reader()
    cell = upd.release_block("v1.26.12.1", list_files, read_file)["cells"][0]
    assert cell["index_build_s"] == 3.65  # not 9.0 (older run), 8.0 (rc1) or 7.0 (v1.26.12)


def test_a_tag_benchmarked_on_26_7_shows_that_cell():
    list_files, read_file = _reader()
    cell = upd.release_block("v1.26.12.1", list_files, read_file)["cells"][3]
    assert (cell["mysql"], cell["build"], cell["index_build_s"]) == ("26.7", "component", 1.91)


def test_a_26_10_result_is_preferred_to_a_26_7_one():
    branch = dict(BRANCH)
    branch["26.10/component/v1.26.12.1-20261229T230000.json"] = _result("26.10", "component", 2.0, 5000.0, 0.99)
    list_files, read_file = _reader(branch)
    cell = upd.release_block("v1.26.12.1", list_files, read_file)["cells"][3]
    assert (cell["mysql"], cell["index_build_s"]) == ("26.10", 2.0)


def test_a_missing_cell_is_an_error():
    branch = {k: v for k, v in BRANCH.items() if not k.startswith("26.7/")}
    list_files, read_file = _reader(branch)
    with pytest.raises(upd.UpdateError, match="MySQL 26.10 component"):
        upd.release_block("v1.26.12.1", list_files, read_file)
    branch = {k: v for k, v in BRANCH.items() if not k.startswith("9.7/")}
    list_files, read_file = _reader(branch)
    with pytest.raises(upd.UpdateError, match="MySQL 9.7 component"):
        upd.release_block("v1.26.12.1", list_files, read_file)


def test_unknown_tag_is_an_error():
    list_files, read_file = _reader()
    with pytest.raises(upd.UpdateError, match="v9.9.9"):
        upd.release_block("v9.9.9", list_files, read_file)


def _sweep_result():
    raw = [
        (10, 0.8086, 1204.3, 0.82, 0.96), (20, 0.9069, 1124.1, 0.87, 1.06),
        (50, 0.9736, 1001.8, 0.99, 1.17), (100, 0.9923, 832.4, 1.21, 1.38),
        (200, 0.9985, 612.2, 1.67, 1.94), (400, 0.9998, 480.6, 2.12, 2.64),
    ]
    return {
        "git_ref": "v1.26.9-21-g4b0789f", "mysql_version": "8.4", "build_path": "plugin",
        "timestamp": "2026-09-29T19:31:02Z", "dataset": "glove50",
        "workload_params": {"rows": 100000, "dim": 50, "holdout_queries": 1000,
                            "distance": "Cosine"},
        "metrics": {
            "index_build_time_s": 36.37118911743164, "knn_qps": 12.701355380684705,
            "ef_search_sweep": [
                {"ef_search": e, "recall_at_10": r, "qps": q, "p50_ms": a, "p99_ms": b}
                for e, r, q, a, b in raw
            ],
        },
    }


def test_sweep_block_matches_the_published_data():
    with open(DATA_FILE, encoding="utf-8") as f:
        existing = json.load(f)["sweep"]
    assert upd.sweep_block(_sweep_result(), existing) == existing


def test_sweep_needs_sweep_points():
    r = _sweep_result()
    r["metrics"]["ef_search_sweep"] = []
    with pytest.raises(upd.UpdateError, match="ef_search_sweep"):
        upd.sweep_block(r, {"build": "x", "host": "y", "dataset": "z", "k": 10})


def test_dump_reproduces_the_committed_file_byte_for_byte():
    with open(DATA_FILE, encoding="utf-8") as f:
        text = f.read()
    assert upd.dump(json.loads(text)) == text


def test_sweep_build_label_comes_from_the_result():
    r = _sweep_result()
    r["mysql_version"], r["build_path"] = "9.7", "component"
    existing = {"dataset": "GloVe 6B 50d", "k": 10, "build": "plugin, MySQL 8.4", "host": "h"}
    assert upd.sweep_block(r, existing)["build"] == "component, MySQL 9.7"
