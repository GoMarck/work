"""Verify package exports in the source tree and import order in an integrated installation."""

import ast
import subprocess
import sys
from pathlib import Path


def test_v2_exports():
    package = Path(__file__).resolve().parents[3] / "python/yr/datasystem/v2"
    stub = ast.parse((package / "__init__.pyi").read_text(encoding="utf-8"))
    entry = ast.parse((package / "__init__.py").read_text(encoding="utf-8"))
    declared = {node.name for node in stub.body if isinstance(node, ast.ClassDef)}
    declared.update(node.targets[0].id for node in stub.body if isinstance(node, ast.Assign))
    imported = {name.name for node in entry.body if isinstance(node, ast.ImportFrom)
                and node.level == 1 and node.module == "_transfer_engine_v2" for name in node.names}
    exports = next(ast.literal_eval(node.value) for node in entry.body if isinstance(node, ast.Assign)
                   and node.targets[0].id == "__all__")
    assert "TransferEngine" in declared
    assert set(exports) == imported == declared


def test_integrated_installation():
    """Run only against the host package containing both compiled extensions."""
    v1 = "from yr.datasystem import TransferEngine as Old"
    v2 = "from yr.datasystem.v2 import TransferEngine as New"
    for first, second in [(v1, v2), (v2, v1)]:
        script = "\n".join([first, second, "import yr.datasystem as ds", "assert Old is not New",
                            "assert ds.TransferEngine is Old", "assert ds.v2.TransferEngine is New"])
        subprocess.run([sys.executable, "-c", script], check=True)
