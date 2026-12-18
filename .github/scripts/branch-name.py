"""Derive the Windows package/version and prerelease identifier from a ref."""
import hashlib
import os
import re


def branch_name(ref, sha):
    slug = re.sub("[^a-zA-Z0-9]+", "-", ref).strip("-")[:39].rstrip("-")
    # A slash, a hyphen and a truncated suffix may share the same slug,
    # even on two branches at the same commit. Keep their test tags separate.
    ref_id = hashlib.sha256(ref.encode()).hexdigest()[:8]
    return f"{slug or 'branch'}-{ref_id}-{sha[:12]}"


if __name__ == "__main__":
    print("name=" + branch_name(os.environ["GITHUB_REF_NAME"], os.environ["GITHUB_SHA"]))
