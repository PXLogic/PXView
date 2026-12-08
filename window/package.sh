#!/bin/bash
# =============================================================================
# package.sh — Windows MinGW dependency bundling for PXView
#
# Run from the repo root (inside MSYS2/UCRT64 shell):
#   bash window/package.sh
#
# Prerequisites:
#   - CMake build + install completed (install.dir/ must exist)
#   - UCRT64 environment active (/ucrt64)
#   - Python installed in UCRT64 (mingw-w64-python provides stdlib + .pyd)
# =============================================================================
set -e

echo "=== package.sh start ==="
echo "Working directory: $(pwd)"
echo "MSYSTEM: ${MSYSTEM:-not set}"

rm -rf package
mkdir package
cd package

# --- PXView executable and resources ---
cp ../install.dir/bin/PXView.exe .
# pxviewd: console-subsystem headless daemon (CLI/automation entry point).
# Shares every runtime DLL with PXView.exe -- resolved by copy-deps.sh below
# against PXView.exe -- so only the binary itself needs copying here.
cp ../install.dir/bin/pxviewd.exe .
# The Qt OpenSSL plugin loads these at runtime, so ldd on the executables
# does not see them. Keep both DLLs from the same toolchain package.
openssl_pc="${MINGW_PREFIX:-/ucrt64}/lib/pkgconfig/openssl.pc"
openssl_major=$(sed -nE 's/^Version:[[:space:]]*([0-9]+)\..*/\1/p' "$openssl_pc")
if [[ -z "$openssl_major" ]]; then
    echo "ERROR: Cannot read the OpenSSL version from $openssl_pc" >&2
    exit 1
fi
cp "../install.dir/bin/libssl-${openssl_major}-x64.dll" \
   "../install.dir/bin/libcrypto-${openssl_major}-x64.dll" .
mkdir -p share/licenses/openssl
cp ../install.dir/share/licenses/openssl/LICENSE share/licenses/openssl/
cp -r ../install.dir/share/PXView/* .
cp -r ../install.dir/share/libsigrokdecode/* .

# --- sigrok firmware (asix-sigma / sysclk-lwla / fx2lafw) ---
# CMake installs these to install.dir/share/sigrok-firmware; PXView looks for
# them in <appdir>/share/sigrok-firmware at runtime (see AppControl::Init,
# which appends that dir to SIGROK_FIRMWARE_PATH). NSIS packs package/ with
# `File /r`, so the copy here is what makes firmware reach the installer.
if [ -d ../install.dir/share/sigrok-firmware ]; then
    mkdir -p share
    cp -r ../install.dir/share/sigrok-firmware share/
    echo "Sigrok firmware files: $(ls share/sigrok-firmware/ 2>/dev/null | wc -l)"
else
    echo "WARNING: ../install.dir/share/sigrok-firmware not found (no firmware packaged)"
fi

echo "=== Copying MinGW DLL dependencies ==="
# --- Resolve MinGW DLL dependencies via ldd ---
# This copies libpython3.14.dll, libgcc_s_seh-1.dll, libstdc++-6.dll, etc.
../window/copy-deps.sh PXView.exe /ucrt64

# --- Qt6 plugins ---
mkdir -p plugins
cp -r /ucrt64/share/qt6/plugins/* .
../window/copy-deps.sh imageformats/qsvg.dll /ucrt64
../window/copy-deps.sh imageformats/qjpeg.dll /ucrt64

# --- Python standard library ---
# Detect Python version from the Python DLL that PXView.exe ACTUALLY links.
# With the deps.cmake fix, PXView.exe links against libpython3.XX.dll (MinGW
# naming). We also check python3XX.dll (python.org naming) as a diagnostic —
# if that's found, it means CMake found the wrong Python and the build is broken.
echo "=== Python version detection ==="

# Diagnostic: check what Python DLL PXView.exe actually links against
PY_LINK_RAW=$(ldd PXView.exe 2>/dev/null | grep -iE '(lib)?python3[0-9._]*\.dll' || true)
echo "PXView.exe Python DLL dependency (ldd):"
echo "$PY_LINK_RAW" | sed 's/^/  /'

PY_VER=""
PY_DLL=""

# Method 1: ldd shows libpython3.XX.dll (MinGW naming — correct)
PY_DLL=$(echo "$PY_LINK_RAW" | grep -oE 'libpython3\.[0-9]+\.dll' | head -1)
if [ -n "$PY_DLL" ]; then
    # libpython3.14.dll -> 3.14
    PY_VER=$(echo "$PY_DLL" | grep -oE '3\.[0-9]+')
    echo "Detected MinGW Python (libpython naming): $PY_DLL -> version $PY_VER"
fi

# Method 2: ldd shows python3XX.dll (python.org MSVC naming — WRONG)
if [ -z "$PY_VER" ]; then
    PY_DLL_MSVC=$(echo "$PY_LINK_RAW" | grep -oE 'python3[0-9]+\.dll' | head -1)
    if [ -n "$PY_DLL_MSVC" ]; then
        echo "ERROR: PXView.exe links against $PY_DLL_MSVC (python.org MSVC build)"
        echo "       This DLL is NOT available at runtime."
        echo "       CMake found the wrong Python. Check deps.cmake MSYS2 detection."
        # Extract version as best-effort: python314.dll -> 3.14
        PY_SHORT=$(echo "$PY_DLL_MSVC" | grep -oE '[0-9]+' | head -1)
        if [ ${#PY_SHORT} -ge 3 ]; then
            PY_VER="${PY_SHORT:0:1}.${PY_SHORT:1}"
            echo "       Extracted version: $PY_VER (using for stdlib copy as fallback)"
        fi
    fi
fi

# Method 3: Fallback — find libpython3.XX.dll in /ucrt64/bin
if [ -z "$PY_VER" ]; then
echo "ldd did not find Python DLL, trying /ucrt64/bin/..."
PY_DLL=$(ls /ucrt64/bin/libpython3*.dll 2>/dev/null | head -1)
    if [ -n "$PY_DLL" ]; then
        PY_VER=$(echo "$(basename "$PY_DLL")" | grep -oE '3\.[0-9]+')
        echo "Found MinGW Python DLL in /ucrt64/bin: $(basename "$PY_DLL") -> version $PY_VER"
    fi
fi

# Method 4: Final fallback — query the python interpreter directly
if [ -z "$PY_VER" ]; then
    echo "Trying python interpreter..."
    PY_VER=$(python -c 'import sys; print(f"{sys.version_info.major}.{sys.version_info.minor}")' 2>/dev/null || true)
    if [ -n "$PY_VER" ]; then
        echo "Detected Python version from interpreter: $PY_VER"
    fi
fi

if [ -z "$PY_VER" ]; then
    echo "WARNING: Could not detect Python version, skipping stdlib"
else
    echo "=== Python version: $PY_VER ==="

    # Copy the FULL Python standard library from MSYS2 (matches the .pyd
    # extension modules copied below, so libffi/_ctypes stay ABI-compatible).
    # NOTE: Do NOT mix in python.org embeddable zip — its libffi-8.dll is a
    # different build than MinGW's _ctypes.pyd and breaks ctypes import.
    MSYS_PYLIB="/ucrt64/lib/python${PY_VER}"
    if [ -d "$MSYS_PYLIB" ]; then
        echo "Copying Python stdlib from MSYS2: $MSYS_PYLIB"
        mkdir -p "lib/python${PY_VER}"
        # Copy everything except the bulky test suite and site-packages junk
        # to keep the package lean while staying self-consistent.
        cp -r "$MSYS_PYLIB"/* "lib/python${PY_VER}/" 2>/dev/null || true
        # Trim the heavyweight test/ idlelib/ turtledemo/ trees (not needed at runtime)
        rm -rf "lib/python${PY_VER}/test" \
               "lib/python${PY_VER}/idlelib" \
               "lib/python${PY_VER}/turtledemo" \
               "lib/python${PY_VER}/__pycache__/test" 2>/dev/null || true
        echo "   [OK] stdlib copied from MSYS2"

        # Verify encodings module exists (critical for Python startup)
        if [ -d "lib/python${PY_VER}/encodings" ]; then
            echo "   [OK] encodings module found"
        else
            echo "   ERROR: encodings module NOT found in lib/python${PY_VER}/"
            echo "   Python will fail with: ModuleNotFoundError: No module named 'encodings'"
        fi
    else
        echo "WARNING: $MSYS_PYLIB not found, skipping stdlib"
    fi

    # Copy MinGW's compiled extension modules (.pyd)
    if [ -d "/ucrt64/lib/python${PY_VER}/lib-dynload" ]; then
        echo "Copying MinGW Python extension modules (.pyd)"
        cp /ucrt64/lib/python${PY_VER}/lib-dynload/*.pyd "lib/python${PY_VER}/" 2>/dev/null || true
        echo "   [OK] .pyd files copied"
    else
        echo "WARNING: /ucrt64/lib/python${PY_VER}/lib-dynload not found"
    fi

    # _ctypes.pyd (loaded by ctypes/__init__.py) links against libffi-8.dll,
    # which is NOT a dependency of libpython3.14.dll (so copy-deps.sh won't
    # pick it up). Copy it explicitly from MinGW so it stays ABI-compatible.
    for ffi in /ucrt64/bin/libffi-8.dll /ucrt64/bin/libffi-7.dll; do
        if [ -f "$ffi" ]; then
            echo "Copying $ffi (required by _ctypes.pyd)"
            cp "$ffi" . 2>/dev/null || true
            break
        fi
    done

    # Copy python3XX._pth if it exists (configures sys.path)
    # NOTE: We deliberately do NOT copy python3XX._pth because it activates
    # Python's isolated mode, which prevents finding lib/pythonX.Y/ stdlib.
    # The appcontrol.cpp sets PYTHONHOME instead, which is the correct approach.
    PY_SHORT=$(echo "$PY_VER" | tr -d '.')
    PTH_FILE="../python/python${PY_SHORT}._pth"
    if [ -f "$PTH_FILE" ]; then
        echo "NOTE: $PTH_FILE exists but NOT copying it (would activate isolated mode)"
    fi
fi

# --- Web UI (Vite web client) ---
if [ -d ../web/dist ]; then
    mkdir -p webui
    cp -r ../web/dist/* webui/
fi

# --- pxview-cli: bundled Python console client (zero pip requirement) ---
# The package already carries the full MinGW Python runtime for the decoders
# (libpython DLL, stdlib, .pyd) -- only python.exe itself is missing. Adding
# it plus the pxview_automation .py sources (installed by CMake into
# share/pxview/python) makes `pxview-cli` work out of the box through the
# generated shim below.
#
# Path isolation: python.exe alone ignores PYTHONHOME (MinGW build keeps its
# compile-time prefix), so we ship a python._pth (isolated mode) that pins
# sys.path to the package's own stdlib + the client sources. The _pth filename
# derives from the EXECUTABLE name (python.exe -> python._pth), so it does NOT
# affect PXView.exe's embedded interpreter (it would look for PXView._pth).
# No system Python, no pip, no PATH modification needed; users who want global
# terminal access simply add this directory to PATH themselves (the .cmd file
# name becomes the command name).
CLI_SRC="../install.dir/share/pxview/python/pxview_automation/cli.py"
PYTHON_EXE=""
for cand in /ucrt64/bin/python.exe /ucrt64/bin/python3.exe; do
    [ -f "$cand" ] && PYTHON_EXE="$cand" && break
done
if [ -f "$CLI_SRC" ] && [ -n "$PYTHON_EXE" ]; then
    echo "=== Bundling pxview-cli (python.exe + automation client) ==="

    # The client sources must land at share/pxview/python -- that is the path
    # python._pth and the Linux wrapper use. CMake installs them under
    # share/pxview/python, but on Windows NTFS is case-insensitive, so they
    # actually end up inside the pre-existing share/PXView/ and the earlier
    # `cp -r ../install.dir/share/PXView/* .` flattened them to ./python.
    # Restore the canonical layout and drop the flattened copy.
    mkdir -p share/pxview
    rm -rf share/pxview/python
    for src in "../install.dir/share/PXView/python" "../install.dir/share/pxview/python"; do
        [ -d "$src" ] && cp -r "$src" share/pxview/ && break
    done
    rm -rf python

    cp "$PYTHON_EXE" python.exe

    # python.exe's own DLLs (libpython3.14.dll etc.) -- same MinGW runtime the
    # decoders use, but ldd the interpreter explicitly to be self-contained.
    ../window/copy-deps.sh python.exe /ucrt64

    # Extension modules' extra DLLs that ldd-on-python.exe cannot see:
    #   _bz2.pyd -> libbz2-1.dll, _lzma.pyd -> liblzma-5.dll
    # (zlib1/libffi are already handled above / by copy-deps of PXView.exe)
    for extra in /ucrt64/bin/libbz2*.dll /ucrt64/bin/liblzma*.dll; do
        [ -f "$extra" ] && cp "$extra" . 2>/dev/null || true
    done

    # Isolated sys.path, relative to python.exe's directory.
    if [ -n "$PY_VER" ]; then
        printf '%s\r\n' \
            "lib/python${PY_VER}" \
            "share/pxview/python" \
            "." \
            > python._pth
    else
        echo "WARNING: PY_VER unknown, python._pth may be wrong"
    fi

    cat > pxview-cli.cmd <<'EOF'
@echo off
rem PXView automation CLI shim.
rem Fully self-contained: python.exe + python._pth (isolated sys.path) +
rem stdlib + pxview_automation sources all live in this install directory.
rem No system Python, no pip install, no PATH modification needed.
rem For global terminal access, add this directory to PATH manually.
"%~dp0python.exe" -m pxview_automation.cli %*
EOF
    echo "   [OK] python.exe + python._pth + pxview-cli.cmd bundled"
else
    echo "NOTE: pxview-cli not bundled (need install.dir/share/pxview/python from 'ninja install' + /ucrt64/bin/python.exe)"
fi

# --- Tauri desktop app (PXView Agent) ---
# The Tauri binary wraps the web UI and spawns PXView.exe --headless.
# It is placed alongside PXView.exe so it can find and launch it.
TAURI_BIN="../web/src-tauri/target/release/pxview-agent.exe"
if [ -f "$TAURI_BIN" ]; then
    echo "=== Copying Tauri desktop app ==="
    cp "$TAURI_BIN" "PXView-Agent.exe"
    # Copy WebView2 bootstrapper if Tauri bundled one
    WEBVIEW2_DIR="../web/src-tauri/target/release/webview2loader"
    if [ -d "$WEBVIEW2_DIR" ]; then
        cp -r "$WEBVIEW2_DIR" .
    fi
    echo "   [OK] PXView-Agent.exe copied"
else
    echo "NOTE: Tauri desktop app not built (skipping). Run: ninja tauri-desktop"
fi

# --- Summary ---
echo "=== package.sh summary ==="
echo "DLLs in package: $(ls *.dll 2>/dev/null | wc -l)"
echo "Sigrok firmware: $([ -d share/sigrok-firmware ] && echo "share/sigrok-firmware ($(ls share/sigrok-firmware | wc -l) files)" || echo 'NOT PACKAGED')"
echo "Python DLLs: $(ls *python*.*.dll 2>/dev/null || echo 'NONE')"
echo "Tauri desktop app: $([ -f PXView-Agent.exe ] && echo 'PXView-Agent.exe [OK]' || echo 'not built')"
if [ -n "$PY_VER" ] && [ -d "lib/python${PY_VER}" ]; then
    echo "Python stdlib: lib/python${PY_VER}/ ($(du -sh lib/python${PY_VER}/ 2>/dev/null | awk '{print $1}'))"
else
    echo "Python stdlib: NOT COPIED"
fi
echo "=== package.sh done ==="
