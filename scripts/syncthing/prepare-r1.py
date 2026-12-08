#!/usr/bin/env python3
"""Prepare an offline Syncthing installation for a HiBy R1."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import secrets
import shutil
import tarfile
from urllib.parse import urlsplit
import xml.etree.ElementTree as ET


VERSION = "2.2.0"
RELEASE = f"syncthing-linux-mipsle-v{VERSION}"
ARCHIVE_SHA256 = "5990c720b067fad0db6f78b52382f2bd2486ab037cd85cd7167739a114891a0c"


def receiver_config(nas_id, address, folder_id, path):
    root = ET.Element("configuration", version="52")
    folder = ET.SubElement(root, "folder", {
        "id": folder_id,
        "label": "Music",
        "path": path,
        "type": "receiveonly",
        "ignorePerms": "true",
        "fsWatcherEnabled": "false",
        "rescanIntervalS": "3600",
    })
    ET.SubElement(folder, "device", id=nas_id)
    for key, value in {"copiers": "1", "hashers": "1", "pullerMaxPendingKiB": "2048"}.items():
        ET.SubElement(folder, key).text = value
    peer = ET.SubElement(root, "device", id=nas_id, name="NAS")
    ET.SubElement(peer, "address").text = address
    gui = ET.SubElement(root, "gui", enabled="true", tls="false")
    ET.SubElement(gui, "address").text = "127.0.0.1:8384"
    ET.SubElement(gui, "apikey").text = secrets.token_hex(24)
    options = ET.SubElement(root, "options")
    for key, value in {
        "listenAddress": "tcp://127.0.0.1:0",
        "globalAnnounceEnabled": "false",
        "localAnnounceEnabled": "false",
        "relaysEnabled": "false",
        "natEnabled": "false",
        "crashReportingEnabled": "false",
        "urAccepted": "-1",
        "startBrowser": "false",
        "autoUpgradeIntervalH": "0",
        "maxFolderConcurrency": "1",
        "maxConcurrentIncomingRequestKiB": "1024",
        "connectionLimitMax": "1",
    }.items():
        ET.SubElement(options, key).text = value
    ET.indent(root)
    return ET.tostring(root, encoding="utf-8", xml_declaration=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    binary_source = parser.add_mutually_exclusive_group(required=True)
    binary_source.add_argument("--archive", type=Path, help=f"official {RELEASE}.tar.gz")
    binary_source.add_argument("--binary", type=Path, help="trusted local MIPS binary from build-r1.sh")
    parser.add_argument("destination", type=Path, help="new directory for the two install files")
    parser.add_argument("--nas-id", required=True, help="NAS Syncthing device ID")
    parser.add_argument("--nas-address", required=True, help="NAS tcp://hostname:22000 address")
    parser.add_argument("--folder-id", default="music", help="folder ID configured on the NAS")
    args = parser.parse_args()
    nas_id = args.nas_id.upper()
    if not re.fullmatch(r"[A-Z2-7]{7}(?:-[A-Z2-7]{7}){7}", nas_id):
        parser.error("invalid NAS device ID format")
    try:
        address = urlsplit(args.nas_address)
        if (address.scheme != "tcp" or not address.hostname or not address.port or
                address.username is not None or any((address.path, address.query, address.fragment))):
            raise ValueError
    except ValueError:
        parser.error("address must use tcp://host:port")
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", args.folder_id):
        parser.error("invalid Syncthing folder ID")
    if args.binary:
        with args.binary.open("rb") as binary:
            args.destination.mkdir(mode=0o700)
            os.umask(0o077)
            with (args.destination / "syncthing").open("xb") as output:
                shutil.copyfileobj(binary, output)
    else:
        with args.archive.open("rb") as source:
            if hashlib.file_digest(source, "sha256").hexdigest() != ARCHIVE_SHA256:
                parser.error("release archive checksum mismatch")
            source.seek(0)
            with tarfile.open(fileobj=source, mode="r:gz") as archive:
                args.destination.mkdir(mode=0o700)
                os.umask(0o077)
                with archive.extractfile(f"{RELEASE}/syncthing") as binary, (args.destination / "syncthing").open("xb") as output:
                    shutil.copyfileobj(binary, output)
    (args.destination / "syncthing").chmod(0o700)
    config = receiver_config(nas_id, args.nas_address, args.folder_id, "/mnt/sd_0/Syncthing Music")
    (args.destination / "config.xml").write_bytes(config)


if __name__ == "__main__":
    main()
