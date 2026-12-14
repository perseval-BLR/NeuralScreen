"""Every field the program stores on its state object is declared (#205, #206).

The state object (main._Pipeline) has __slots__: a field that is not listed
cannot be set, and setting it raises AttributeError. 2.7.1 stored a new field
(gpu_scan_mark) without listing it, and the program failed on its first frame
on every machine. Nothing caught it, because the only code that set it runs
inside the real frame loop.

Checked by reading the source (no program started): every assignment
`st.<name> = ...` (and `setattr(st, "<name>", ...)`) in main.py and app/*.py
names a field in _Pipeline.__slots__.

Run:  runtime\\python.exe tests\\test_state_slots.py
"""
import ast
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent


def _slots() -> set:
    tree = ast.parse((BASE / "main.py").read_text(encoding="utf-8"))
    for node in ast.walk(tree):
        if isinstance(node, ast.ClassDef) and node.name == "_Pipeline":
            for item in node.body:
                if (isinstance(item, ast.Assign) and any(
                        isinstance(t, ast.Name) and t.id == "__slots__" for t in item.targets)):
                    return {elt.value for elt in item.value.elts
                            if isinstance(elt, ast.Constant) and isinstance(elt.value, str)}
    raise RuntimeError("main._Pipeline.__slots__ not found")


def _assignments(path: Path):
    tree = ast.parse(path.read_text(encoding="utf-8"))
    for node in ast.walk(tree):
        targets = []
        if isinstance(node, ast.Assign):
            targets = node.targets
        elif isinstance(node, (ast.AugAssign, ast.AnnAssign)):
            targets = [node.target]
        for target in targets:
            for t in ast.walk(target):
                if (isinstance(t, ast.Attribute) and isinstance(t.value, ast.Name)
                        and t.value.id == "st" and isinstance(t.ctx, ast.Store)):
                    yield t.attr, node.lineno
        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
                and node.func.id == "setattr" and len(node.args) >= 2
                and isinstance(node.args[0], ast.Name) and node.args[0].id == "st"
                and isinstance(node.args[1], ast.Constant)):
            yield node.args[1].value, node.lineno


def main() -> int:
    slots = _slots()
    files = [BASE / "main.py"] + sorted((BASE / "app").glob("*.py"))
    missing = []
    count = 0
    for path in files:
        for name, line in _assignments(path):
            count += 1
            if name not in slots:
                missing.append(f"{path.relative_to(BASE)}:{line} sets st.{name}")
    print(f"    {count} assignments to the state object, {len(slots)} declared fields")
    for m in missing:
        print("FAIL:", m, "- not in main._Pipeline.__slots__ (AttributeError at run time)")
    if missing:
        return 1
    print("OK: every field the program stores on its state object is declared")
    return 0


if __name__ == "__main__":
    sys.exit(main())
