"""Run locally with python3 .github/scripts/test-branch-name.py."""
import re
import runpy
from pathlib import Path

branch_name = runpy.run_path(str(Path(__file__).with_name("branch-name.py")))["branch_name"]
sha = "acbd" * 10
refs = ["feature/video", "feature-video", "feature--video", "x" * 300, "普通", "validation-run", "ordinary"]
names = [branch_name(ref, sha) for ref in refs]
assert len(set(names)) == len(refs)
assert names[0] != branch_name(refs[1], "1" * 40)
for name in names:
    assert re.fullmatch(r"[a-zA-Z0-9-]{1,61}", name)
    assert "--" not in name
    assert name.endswith("-" + sha[:12])
