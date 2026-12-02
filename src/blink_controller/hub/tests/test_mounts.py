"""Mounted folders, not the container's own filesystem (BLINK_HUB_REQUIRE_MOUNTS)."""

from __future__ import annotations

from pathlib import Path

import pytest

from blink_hub import mounts
from blink_hub.hub import Hub

from conftest import make_settings

# The real lines from the hub's container on the home server (2026-11-22), trimmed.
SERVER = """\
3489 3375 0:137 / / rw,relatime - zfs mira/55aac17de97b rw,xattr,posixacl,casesensitive
3491 3489 0:264 / /proc rw,nosuid,nodev,noexec,relatime - proc proc rw
3498 3489 0:52 /appdata/blink-hub /data rw,nosuid,nodev,noatime - fuse.shfs shfs rw,user_id=0,group_id=0
3499 3489 0:52 /media_share/Blink /share rw,nosuid,nodev,noatime - fuse.shfs shfs rw,user_id=0,group_id=0
"""

MISSING_SHARE = """\
3489 3375 0:137 / / rw,relatime - overlay overlay rw,lowerdir=/x
3498 3489 0:52 /appdata/blink-hub /data rw,noatime - fuse.shfs shfs rw
"""


def test_the_servers_folders_are_mounts_and_the_app_is_not():
    found = mounts.parse_mountinfo(SERVER)
    share = mounts.mount_for(Path("/share/clips/front"), found)
    assert share == mounts.Mount(point="/share", root="/media_share/Blink", fstype="fuse.shfs", source="shfs")
    assert mounts.mount_for(Path("/data"), found).root == "/appdata/blink-hub"
    assert mounts.mount_for(Path("/app/web"), found).point == "/"
    assert mounts.mount_for(Path("/sharewolf"), found).point == "/"  # a name prefix is not a folder prefix


def test_escaped_names():
    line = "1 0 0:1 /my\\040share /mnt/a\\040b rw - ext4 /dev/sda1 rw\n"
    m = mounts.parse_mountinfo(line)[0]
    assert (m.point, m.root) == ("/mnt/a b", "/my share")


def test_where_reads_the_file(tmp_path):
    info = tmp_path / "mountinfo"
    info.write_text(SERVER)
    share = mounts.where(Path("/share"), info)
    assert share.own_mount and "fuse.shfs shfs:/media_share/Blink at /share" in share.describe()
    app = mounts.where(Path("/app"), info)
    assert not app.own_mount and "container's own filesystem" in app.describe()
    unknown = mounts.where(Path("/share"), tmp_path / "missing")
    assert not unknown.known and not unknown.own_mount


async def test_the_hub_refuses_to_start_when_the_share_is_not_mounted(tmp_path, monkeypatch):
    info = tmp_path / "mountinfo"
    info.write_text(MISSING_SHARE)
    monkeypatch.setattr(mounts, "MOUNTINFO", info)
    monkeypatch.setattr(mounts.where, "__defaults__", (info,))
    hub = Hub(make_settings(tmp_path, require_mounts=True))
    with pytest.raises(RuntimeError) as caught:
        await hub.start()
    assert "refusing to start" in str(caught.value) and "BLINK_HUB_REQUIRE_MOUNTS" in str(caught.value)
    assert not (tmp_path / "share").exists()  # nothing was written before the check


async def test_without_the_requirement_it_starts_anyway(tmp_path, monkeypatch):
    info = tmp_path / "mountinfo"
    info.write_text(MISSING_SHARE)
    monkeypatch.setattr(mounts.where, "__defaults__", (info,))
    hub = Hub(make_settings(tmp_path, require_mounts=False))
    await hub.start()
    try:
        assert set(hub.storage()) == {"share", "data"}
    finally:
        await hub.stop()
