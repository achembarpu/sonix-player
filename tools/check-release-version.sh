#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 SYSTEM_INFO_JSON" >&2
    exit 2
fi

SYSTEM_INFO=$1

python3 - "$SYSTEM_INFO" <<'PY'
import json
import os
import re
import sys

path = sys.argv[1]
try:
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
except Exception as exc:
    print(f"check-release-version: cannot read {path}: {exc}", file=sys.stderr)
    sys.exit(1)

def get(name):
    lowered = name.lower()
    for key, value in data.items():
        if key.lower() == lowered:
            return value
    return None

def reject(message):
    print(f"check-release-version: {message}", file=sys.stderr)
    sys.exit(1)

if not isinstance(data, dict):
    reject("top-level JSON value must be an object")

os_version = get("OS_version")
build_version = get("build_version")
device_name = get("device-name")

if not isinstance(os_version, str) or not os_version.strip():
    reject("OS_version must be a non-empty string")
if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", os_version.strip()):
    reject(f"OS_version must be strict semver X.Y.Z, got {os_version!r}")
if os_version.strip() != os_version:
    reject("OS_version must not have leading or trailing whitespace")

if not isinstance(build_version, str) or not build_version.strip():
    reject("build_version must be a non-empty string")
normalized_build = build_version.strip().lower()
if normalized_build in {"dev", "-dev", "unknown", "unreleased", "unset", "none"}:
    reject(f"build_version must not be a placeholder, got {build_version!r}")
if normalized_build.startswith("dev-") or normalized_build.startswith("dev."):
    reject(f"build_version must not be a development build, got {build_version!r}")

if not isinstance(device_name, str) or not device_name.strip():
    reject("device-name must be a non-empty string")

release_tag = os.environ.get("RELEASE_TAG") or ""
if not release_tag and os.environ.get("GITHUB_REF_TYPE") == "tag":
    release_tag = os.environ.get("GITHUB_REF_NAME") or ""
if release_tag:
    tag_version = release_tag.strip()
    if tag_version.startswith("v"):
        tag_version = tag_version[1:]
    if tag_version != os_version.strip():
        reject(f"OS_version {os_version!r} does not match release tag {release_tag!r}")
PY
