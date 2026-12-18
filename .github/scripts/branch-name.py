"""Derive the Windows package/version and prerelease identifier from a ref."""
import os
import re


def branch_name(ref, sha):
    slug = re.sub("[^a-zA-Z0-9]+", "-", ref).strip("-")[:48].rstrip("-")
    return f"{slug or 'branch'}-{sha[:12]}"


if __name__ == "__main__":
    print("name=" + branch_name(os.environ["GITHUB_REF_NAME"], os.environ["GITHUB_SHA"]))
