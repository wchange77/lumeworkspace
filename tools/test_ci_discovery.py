# SPDX-License-Identifier: GPL-3.0-only
"""Guard for the CI command `python3 -m unittest discover -s tools -p 'test_*.py'`.

unittest discovery only descends into packages, so a test_*.py in a directory without
__init__.py is never collected and never fails: it just does not run.
"""

from __future__ import annotations

import unittest
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent


class CiDiscoveryTest(unittest.TestCase):
    def test_every_test_module_under_tools_is_reachable_by_discovery(self) -> None:
        orphans = []
        for test_file in sorted(TOOLS_DIR.rglob("test_*.py")):
            pkg = test_file.parent
            while pkg != TOOLS_DIR:
                if not (pkg / "__init__.py").is_file():
                    orphans.append(f"{test_file.relative_to(TOOLS_DIR).as_posix()} (no {pkg.relative_to(TOOLS_DIR).as_posix()}/__init__.py)")
                    break
                pkg = pkg.parent
        self.assertEqual(orphans, [], "test modules that `unittest discover -s tools` silently skips")


if __name__ == "__main__":
    unittest.main()
