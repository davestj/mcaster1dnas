#!/bin/bash
# =============================================================================
# Mcaster1DNAS — Debian/Ubuntu .deb Package Builder
#
# Builds mcaster1dnas_<version>_amd64.deb from source tree.
#
# Usage:
#   cd install/deb
#   ./build-deb.sh                  # Auto-detect version from ../../VERSION
#   ./build-deb.sh 2.5.3-sec        # Override version
#
# Options (environment):
#   SKIP_BUILD=1         Package an already built src/mcaster1 (no configure / make clean / make)
#   REPO_ROOT=<dir>      Source tree to package from (default: this repo). Use a clean worktree
#                        of the release commit so the production build in this repo is untouched.
#   SIGN=1               GPG sign: the binary (src/mcaster1.sig, armored detached) with BIN_KEY,
#                        then the .deb (<deb>.asc) with DEB_KEY; both signatures are verified, and
#                        <deb>.md5 / <deb>.sha256 are written. gpg asks for the passphrase.
#   BIN_KEY=<id>         Binary signing key (default FBBA271A411228C8, Keysmith Binary Code Signing 2026;
#                        public key mcaster1-keysmith-binary-2026.asc. Old key: C0BA696674884DAA)
#   DEB_KEY=<id>         Package signing key (default A1E1FFEDC7E79F5B, Keysmith Debian Package Signing 2026;
#                        public key mcaster1-keysmith-debian-2026.asc. Old key: 939D89481C7B121E)
#   GNUPGHOME=<dir>      Keyring that holds the secret keys (gpg default if unset)
#
# Supported targets:
#   Debian 12 (Bookworm), Debian 11 (Bullseye)
#   Ubuntu 22.04 (Jammy), Ubuntu 24.04 (Noble)
#
# Requirements:
#   dpkg-deb, fakeroot, build-essential, autoconf, automake, libtool
#   + all Mcaster1DNAS build dependencies (see debian/control)
#
# Copyright 2026 MediaCast1 LLC — David St John <davestj@mcaster1.com>
# Licensed under GNU GPL v2
# =============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${REPO_ROOT:-${SCRIPT_DIR}/../..}" && pwd)"
SKIP_BUILD="${SKIP_BUILD:-0}"
SIGN="${SIGN:-0}"
BIN_KEY="${BIN_KEY:-FBBA271A411228C8}"
DEB_KEY="${DEB_KEY:-A1E1FFEDC7E79F5B}"

# Version
if [ -n "${1:-}" ]; then
    VERSION="$1"
else
    VERSION="$(cat "${REPO_ROOT}/VERSION" 2>/dev/null || echo "0.0.0")"
fi

# Strip any leading 'v'
VERSION="${VERSION#v}"

PKG_NAME="mcaster1dnas"
PKG_ARCH="amd64"
PKG_DIR="${SCRIPT_DIR}/${PKG_NAME}_${VERSION}_${PKG_ARCH}"
INSTALL_PREFIX="/usr"
CONF_DIR="/etc/mcaster1dnas"
DATA_DIR="/usr/share/mcaster1dnas"
LOG_DIR="/var/log/mcaster1dnas"
RUN_DIR="/run/mcaster1dnas"

echo "=========================================="
echo "  Mcaster1DNAS .deb Package Builder"
echo "  Version:  ${VERSION}"
echo "  Arch:     ${PKG_ARCH}"
echo "  Output:   ${PKG_DIR}.deb"
echo "=========================================="

# ---- Step 1: Build from source ----
echo ""
echo "[1/5] Building from source..."
cd "${REPO_ROOT}"
if [ "${SKIP_BUILD}" = "1" ]; then
    echo "  SKIP_BUILD=1: using the existing ${REPO_ROOT}/src/mcaster1"
    [ -x src/mcaster1 ] || { echo "ERROR: src/mcaster1 not built"; exit 1; }
else

if [ ! -f configure ]; then
    autoreconf -fi
fi

CFLAGS="-g -O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Wformat-security" \
LDFLAGS="-Wl,-z,relro,-z,now" \
./configure --prefix="${INSTALL_PREFIX}" \
            --sysconfdir="/etc" \
            --localstatedir="/var" \
            --with-openssl \
            --with-curl \
            --with-ogg \
            --with-vorbis \
            --with-theora \
            --with-speex

make clean
make -j"$(nproc)"
fi
echo "  Binary reports: $(src/mcaster1 -v 2>&1 | head -1)"

# Sign the exact binary that goes into the package (nothing may change it afterwards)
rm -f src/mcaster1.sig
if [ "${SIGN}" = "1" ]; then
    echo "  Signing the binary with ${BIN_KEY}..."
    gpg --local-user "${BIN_KEY}" --armor --detach-sign --output src/mcaster1.sig src/mcaster1
    gpg --verify src/mcaster1.sig src/mcaster1
fi

# ---- Step 2: Create package directory structure ----
echo ""
echo "[2/5] Creating package structure..."
rm -rf "${PKG_DIR}"

# Binary
install -Dm755 src/mcaster1 "${PKG_DIR}${INSTALL_PREFIX}/bin/mcaster1"

# Binary GPG signature (if present)
if [ -f src/mcaster1.sig ]; then
    install -Dm644 src/mcaster1.sig "${PKG_DIR}${INSTALL_PREFIX}/bin/mcaster1.sig"
    echo "  Binary signature included"
fi

# Configuration (marked as conffiles so dpkg preserves user edits)
install -Dm640 "${SCRIPT_DIR}/debian/mcaster1dnas.yaml" "${PKG_DIR}${CONF_DIR}/mcaster1dnas.yaml"

# Systemd service
install -Dm644 "${SCRIPT_DIR}/debian/mcaster1-dnas.service" "${PKG_DIR}/lib/systemd/system/mcaster1-dnas.service"

# Web interface
mkdir -p "${PKG_DIR}${DATA_DIR}"
cp -r web "${PKG_DIR}${DATA_DIR}/web"
cp -r admin "${PKG_DIR}${DATA_DIR}/admin"

# Documentation
mkdir -p "${PKG_DIR}${INSTALL_PREFIX}/share/doc/${PKG_NAME}"
cp README.md "${PKG_DIR}${INSTALL_PREFIX}/share/doc/${PKG_NAME}/" 2>/dev/null || true
cp CHANGELOG.md "${PKG_DIR}${INSTALL_PREFIX}/share/doc/${PKG_NAME}/" 2>/dev/null || true
cp LICENSE.md "${PKG_DIR}${INSTALL_PREFIX}/share/doc/${PKG_NAME}/copyright" 2>/dev/null || true
if [ -d docs ]; then
    cp -r docs "${PKG_DIR}${DATA_DIR}/docs"
fi

# Log directory (created by postinst, but define structure)
mkdir -p "${PKG_DIR}${LOG_DIR}"

# PID directory (tmpfiles.d)
install -Dm644 "${SCRIPT_DIR}/debian/mcaster1dnas.tmpfiles" \
    "${PKG_DIR}${INSTALL_PREFIX}/lib/tmpfiles.d/mcaster1dnas.conf"

# Logrotate
install -Dm644 "${SCRIPT_DIR}/debian/mcaster1dnas.logrotate" \
    "${PKG_DIR}/etc/logrotate.d/mcaster1dnas"

# ---- Step 3: Create DEBIAN control files ----
echo ""
echo "[3/5] Creating DEBIAN control files..."
mkdir -p "${PKG_DIR}/DEBIAN"

# Calculate installed size in KB
INSTALLED_SIZE=$(du -sk "${PKG_DIR}" | cut -f1)

# Generate control file
sed -e "s/@VERSION@/${VERSION}/g" \
    -e "s/@ARCH@/${PKG_ARCH}/g" \
    -e "s/@INSTALLED_SIZE@/${INSTALLED_SIZE}/g" \
    "${SCRIPT_DIR}/debian/control.in" > "${PKG_DIR}/DEBIAN/control"

# conffiles — tell dpkg which files are user-editable config
cat > "${PKG_DIR}/DEBIAN/conffiles" << 'EOF'
/etc/mcaster1dnas/mcaster1dnas.yaml
EOF

# postinst script
install -m755 "${SCRIPT_DIR}/debian/postinst" "${PKG_DIR}/DEBIAN/postinst"

# prerm script
install -m755 "${SCRIPT_DIR}/debian/prerm" "${PKG_DIR}/DEBIAN/prerm"

# postrm script
install -m755 "${SCRIPT_DIR}/debian/postrm" "${PKG_DIR}/DEBIAN/postrm"

# ---- Step 4: Set permissions ----
echo ""
echo "[4/5] Setting permissions..."
# Binary
chmod 755 "${PKG_DIR}${INSTALL_PREFIX}/bin/mcaster1"
# Config must be readable by mcaster1 user
chmod 640 "${PKG_DIR}${CONF_DIR}/mcaster1dnas.yaml"
# Web files readable
find "${PKG_DIR}${DATA_DIR}" -type f -exec chmod 644 {} \;
find "${PKG_DIR}${DATA_DIR}" -type d -exec chmod 755 {} \;

# ---- Step 5: Build the .deb ----
echo ""
echo "[5/5] Building .deb package..."
cd "${SCRIPT_DIR}"
fakeroot dpkg-deb --build "${PKG_DIR}"

# Show result
DEB_FILE="${PKG_DIR}.deb"
if [ -f "${DEB_FILE}" ]; then
    echo ""
    echo "=========================================="
    echo "  SUCCESS"
    echo "  Package: ${DEB_FILE}"
    echo "  Size:    $(du -h "${DEB_FILE}" | cut -f1)"
    echo ""
    echo "  Install:"
    echo "    sudo dpkg -i ${DEB_FILE}"
    echo "    sudo apt-get -f install    # resolve deps"
    echo ""
    echo "  Or use apt directly:"
    echo "    sudo apt install ./${PKG_NAME}_${VERSION}_${PKG_ARCH}.deb"
    echo "=========================================="
    dpkg-deb --info "${DEB_FILE}"
    if [ "${SIGN}" = "1" ]; then
        echo ""
        echo "Signing the package with ${DEB_KEY}..."
        DEB_NAME="$(basename "${DEB_FILE}")"
        rm -f "${DEB_FILE}.asc"
        gpg --local-user "${DEB_KEY}" --armor --detach-sign --output "${DEB_FILE}.asc" "${DEB_FILE}"
        gpg --verify "${DEB_FILE}.asc" "${DEB_FILE}"
        (cd "${SCRIPT_DIR}/../.." && md5sum "install/deb/${DEB_NAME}" > "install/deb/${DEB_NAME}.md5" \
                                 && sha256sum "install/deb/${DEB_NAME}" > "install/deb/${DEB_NAME}.sha256")
        echo "  Signature: ${DEB_FILE}.asc"
        echo "  Checksums: ${DEB_FILE}.md5, ${DEB_FILE}.sha256"
    fi
else
    echo "ERROR: .deb file not created"
    exit 1
fi
