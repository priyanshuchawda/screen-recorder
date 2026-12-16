"""Installed-app OAuth with system browser and DPAPI-protected local tokens."""

from __future__ import annotations

import ctypes
import os
from ctypes import wintypes
from pathlib import Path
from typing import Any

SCOPES = ["https://www.googleapis.com/auth/youtube.force-ssl"]
APP_ENTROPY = b"ScreenRecorder.YouTube.OAuth.v1"


class DataBlob(ctypes.Structure):
    _fields_ = [("cbData", wintypes.DWORD), ("pbData", ctypes.POINTER(ctypes.c_byte))]


def _blob(data: bytes) -> tuple[DataBlob, Any]:
    buf = ctypes.create_string_buffer(data)
    return DataBlob(len(data), ctypes.cast(buf, ctypes.POINTER(ctypes.c_byte))), buf


def protect(data: bytes) -> bytes:
    if os.name != "nt":
        raise OSError("YouTube token storage requires Windows DPAPI")
    source, _source_buf = _blob(data)
    entropy, _entropy_buf = _blob(APP_ENTROPY)
    output = DataBlob()
    crypt = ctypes.windll.crypt32
    crypt.CryptProtectData.argtypes = [ctypes.POINTER(DataBlob), wintypes.LPCWSTR,
        ctypes.POINTER(DataBlob), ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD,
        ctypes.POINTER(DataBlob)]
    crypt.CryptProtectData.restype = wintypes.BOOL
    ctypes.windll.kernel32.LocalFree.argtypes = [ctypes.c_void_p]
    ctypes.windll.kernel32.LocalFree.restype = ctypes.c_void_p
    if not crypt.CryptProtectData(
            ctypes.byref(source), "ScreenRecorder YouTube token",
            ctypes.byref(entropy), None, None, 0x1, ctypes.byref(output)):
        raise ctypes.WinError()
    try:
        return ctypes.string_at(output.pbData, output.cbData)
    finally:
        ctypes.windll.kernel32.LocalFree(output.pbData)


def unprotect(data: bytes) -> bytes:
    if os.name != "nt":
        raise OSError("YouTube token storage requires Windows DPAPI")
    source, _source_buf = _blob(data)
    entropy, _entropy_buf = _blob(APP_ENTROPY)
    output = DataBlob()
    crypt = ctypes.windll.crypt32
    crypt.CryptUnprotectData.argtypes = [ctypes.POINTER(DataBlob),
        ctypes.POINTER(wintypes.LPWSTR), ctypes.POINTER(DataBlob), ctypes.c_void_p,
        ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(DataBlob)]
    crypt.CryptUnprotectData.restype = wintypes.BOOL
    ctypes.windll.kernel32.LocalFree.argtypes = [ctypes.c_void_p]
    ctypes.windll.kernel32.LocalFree.restype = ctypes.c_void_p
    if not crypt.CryptUnprotectData(
            ctypes.byref(source), None, ctypes.byref(entropy), None, None, 0,
            ctypes.byref(output)):
        raise ctypes.WinError()
    try:
        return ctypes.string_at(output.pbData, output.cbData)
    finally:
        ctypes.windll.kernel32.LocalFree(output.pbData)


def token_path() -> Path:
    root = Path(os.environ.get("APPDATA", Path.home())) / "ScreenRecorder" / "YouTube"
    root.mkdir(parents=True, exist_ok=True)
    return root / "oauth.dpapi"


def connect(client_file: Path, destination: Path | None = None):
    """Open Google's system browser once, then protect refresh token at rest."""
    from google_auth_oauthlib.flow import InstalledAppFlow
    from googleapiclient.discovery import build

    flow = InstalledAppFlow.from_client_secrets_file(
        str(client_file), SCOPES, autogenerate_code_verifier=True)
    credentials = flow.run_local_server(port=0, open_browser=True,
                                        access_type="offline", prompt="consent")
    channel = build("youtube", "v3", credentials=credentials,
                    cache_discovery=False).channels().list(
                        part="id,snippet", mine=True).execute().get("items", [])
    if not channel:
        raise RuntimeError("The authorized Google account has no YouTube channel")
    _store_credentials(credentials, destination or token_path())
    return {"channel_id": channel[0].get("id", ""),
            "channel_title": channel[0].get("snippet", {}).get("title", "")}


def load_credentials(path: Path | None = None):
    from google.oauth2.credentials import Credentials
    import json
    target = path or token_path()
    if not target.is_file():
        raise FileNotFoundError("YouTube account is not connected")
    credentials = Credentials.from_authorized_user_info(
        json.loads(unprotect(target.read_bytes())), SCOPES)
    if credentials.expired:
        if not credentials.refresh_token:
            raise RuntimeError("YouTube authorization expired; reconnect the account in Settings")
        from google.auth.transport.requests import Request
        credentials.refresh(Request())
        _store_credentials(credentials, target)
    return credentials


def _store_credentials(credentials: Any, target: Path) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(protect(credentials.to_json().encode("utf-8")))
    if os.name == "nt":
        os.chmod(target, 0o600)


def disconnect(path: Path | None = None) -> None:
    target = path or token_path()
    if target.exists():
        target.unlink()
