"""Make a file or folder readable by the current user only, and prove it.

POSIX: mode 0600 / 0700, owned by us.
Windows: `os.chmod` cannot express this, and a second drive usually grants
"Authenticated Users" modify rights by inheritance. So the access list is
replaced with one entry for the current user, inheritance is cut, and the result
is read back and checked. All through advapi32; no external program.
"""

from __future__ import annotations

import os
import re
import stat
import sys
from pathlib import Path


class InsecureStore(Exception):
    """The filesystem would not give us an owner-only file. Nothing secret was written."""


if sys.platform == "win32":
    import ctypes
    from ctypes import wintypes

    _advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
    _kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    _SE_FILE_OBJECT = 1
    _DACL = 0x00000004
    _PROTECTED_DACL = 0x80000000
    _SDDL_REVISION_1 = 1
    _TOKEN_QUERY = 0x0008
    _TOKEN_USER = 1

    _kernel32.GetCurrentProcess.restype = wintypes.HANDLE
    _kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    _kernel32.LocalFree.argtypes = [ctypes.c_void_p]
    _kernel32.LocalFree.restype = ctypes.c_void_p
    _advapi32.OpenProcessToken.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE),
    ]
    _advapi32.OpenProcessToken.restype = wintypes.BOOL
    _advapi32.GetTokenInformation.argtypes = [
        wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD),
    ]
    _advapi32.GetTokenInformation.restype = wintypes.BOOL
    _advapi32.ConvertSidToStringSidW.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(wintypes.LPWSTR),
    ]
    _advapi32.ConvertSidToStringSidW.restype = wintypes.BOOL
    _advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(wintypes.ULONG),
    ]
    _advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW.restype = wintypes.BOOL
    _advapi32.GetSecurityDescriptorDacl.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(wintypes.BOOL), ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(wintypes.BOOL),
    ]
    _advapi32.GetSecurityDescriptorDacl.restype = wintypes.BOOL
    _advapi32.SetNamedSecurityInfoW.argtypes = [
        wintypes.LPCWSTR, ctypes.c_int, wintypes.DWORD, ctypes.c_void_p, ctypes.c_void_p,
        ctypes.c_void_p, ctypes.c_void_p,
    ]
    _advapi32.SetNamedSecurityInfoW.restype = wintypes.DWORD
    _advapi32.GetNamedSecurityInfoW.argtypes = [
        wintypes.LPCWSTR, ctypes.c_int, wintypes.DWORD, ctypes.c_void_p, ctypes.c_void_p,
        ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p),
    ]
    _advapi32.GetNamedSecurityInfoW.restype = wintypes.DWORD
    _advapi32.ConvertSecurityDescriptorToStringSecurityDescriptorW.argtypes = [
        ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, ctypes.POINTER(wintypes.LPWSTR),
        ctypes.POINTER(wintypes.ULONG),
    ]
    _advapi32.ConvertSecurityDescriptorToStringSecurityDescriptorW.restype = wintypes.BOOL

    _sid_cache: str | None = None

    def _user_sid() -> str:
        global _sid_cache
        if _sid_cache:
            return _sid_cache
        token = wintypes.HANDLE()
        if not _advapi32.OpenProcessToken(
            _kernel32.GetCurrentProcess(), _TOKEN_QUERY, ctypes.byref(token)
        ):
            raise InsecureStore("cannot read the current user's identity")
        try:
            size = wintypes.DWORD(0)
            _advapi32.GetTokenInformation(token, _TOKEN_USER, None, 0, ctypes.byref(size))
            buffer = ctypes.create_string_buffer(size.value)
            if not _advapi32.GetTokenInformation(
                token, _TOKEN_USER, buffer, size, ctypes.byref(size)
            ):
                raise InsecureStore("cannot read the current user's identity")
            # TOKEN_USER starts with a pointer to the SID.
            sid_pointer = ctypes.cast(buffer, ctypes.POINTER(ctypes.c_void_p))[0]
            text = wintypes.LPWSTR()
            if not _advapi32.ConvertSidToStringSidW(sid_pointer, ctypes.byref(text)):
                raise InsecureStore("cannot read the current user's identity")
            try:
                _sid_cache = str(text.value)
            finally:
                _kernel32.LocalFree(text)
        finally:
            _kernel32.CloseHandle(token)
        return _sid_cache

    def _dacl_text(path: Path) -> str:
        descriptor = ctypes.c_void_p()
        error = _advapi32.GetNamedSecurityInfoW(
            str(path), _SE_FILE_OBJECT, _DACL, None, None, None, None,
            ctypes.byref(descriptor),
        )
        if error:
            raise InsecureStore(f"cannot read the access list (Windows error {error})")
        try:
            text = wintypes.LPWSTR()
            if not _advapi32.ConvertSecurityDescriptorToStringSecurityDescriptorW(
                descriptor, _SDDL_REVISION_1, _DACL, ctypes.byref(text), None
            ):
                raise InsecureStore("cannot read the access list")
            try:
                return str(text.value)
            finally:
                _kernel32.LocalFree(text)
        finally:
            _kernel32.LocalFree(descriptor)

    def restrict_to_owner(path: Path, *, is_dir: bool = False) -> None:
        flags = "OICI" if is_dir else ""
        sddl = f"D:P(A;{flags};FA;;;{_user_sid()})"
        descriptor = ctypes.c_void_p()
        if not _advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl, _SDDL_REVISION_1, ctypes.byref(descriptor), None
        ):
            raise InsecureStore("cannot build an owner-only access list")
        try:
            present, defaulted = wintypes.BOOL(), wintypes.BOOL()
            dacl = ctypes.c_void_p()
            if not _advapi32.GetSecurityDescriptorDacl(
                descriptor, ctypes.byref(present), ctypes.byref(dacl), ctypes.byref(defaulted)
            ):
                raise InsecureStore("cannot build an owner-only access list")
            error = _advapi32.SetNamedSecurityInfoW(
                str(path), _SE_FILE_OBJECT, _DACL | _PROTECTED_DACL, None, None, dacl, None
            )
            if error:
                raise InsecureStore(
                    f"this drive refused an owner-only access list (Windows error {error})"
                )
        finally:
            _kernel32.LocalFree(descriptor)

    def owner_only(path: Path) -> tuple[bool, str]:
        """True when every 'allow' entry on the access list names the current user."""
        try:
            text = _dacl_text(path)
        except InsecureStore as error:
            return False, str(error)
        entries = re.findall(r"\(([^)]*)\)", text)
        allowed = [e.split(";") for e in entries if e.split(";")[0] == "A"]
        if not allowed:
            return False, "the access list has no entry for the current user"
        me = _user_sid().upper()
        others = sum(1 for entry in allowed if entry[-1].upper() != me)
        if others:
            return False, f"{others} other account(s) or group(s) can open it"
        return True, "current user only"

else:

    def restrict_to_owner(path: Path, *, is_dir: bool = False) -> None:
        try:
            os.chmod(path, 0o700 if is_dir else 0o600)
        except OSError as error:
            raise InsecureStore(f"chmod failed ({error.strerror})") from None

    def owner_only(path: Path) -> tuple[bool, str]:
        try:
            info = os.stat(path)
        except OSError as error:
            return False, f"cannot stat ({error.strerror})"
        if info.st_uid != os.getuid():
            return False, "owned by another user"
        if stat.S_IMODE(info.st_mode) & 0o077:
            return False, f"mode {stat.S_IMODE(info.st_mode):04o} lets group or others in"
        return True, "current user only"


def private_dir(path: Path) -> Path:
    """Create `path` if needed, make it owner-only, verify, and return it."""
    path.mkdir(parents=True, exist_ok=True)
    restrict_to_owner(path, is_dir=True)
    good, detail = owner_only(path)
    if not good:
        raise InsecureStore(f"folder is not private: {detail}")
    return path


def write_private(path: Path, data: bytes) -> None:
    """Atomically write an owner-only file. The secret is written only after the
    empty temporary file has been locked down and checked."""
    private_dir(path.parent)
    temporary = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    descriptor = os.open(
        temporary,
        os.O_WRONLY | os.O_CREAT | os.O_TRUNC | getattr(os, "O_BINARY", 0),
        0o600,
    )
    try:
        try:
            restrict_to_owner(temporary)
            good, detail = owner_only(temporary)
            if not good:
                raise InsecureStore(f"file would not be private: {detail}")
            os.write(descriptor, data)
            os.fsync(descriptor)
        finally:
            os.close(descriptor)
        os.replace(temporary, path)
    except BaseException:
        if temporary.exists():
            temporary.unlink()
        raise
    good, detail = owner_only(path)
    if not good:
        path.unlink(missing_ok=True)
        raise InsecureStore(f"file is not private after writing: {detail}")
