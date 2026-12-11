#!/usr/bin/env bash
set -e

# ==============================================================================
# wayRDP Server - Installer Script
# Builds, installs, and sets up systemd user service for wayrdp
# ==============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_INSTALL_DIR="${HOME}/.local/bin"
SYSTEMD_USER_DIR="${HOME}/.config/systemd/user"
CONFIG_FILE="${HOME}/.config/wayrdp.env"

echo "=== wayRDP Server Installer ==="

# 1. Check Package Manager & Prerequisites
check_dependencies() {
    local missing=()
    echo "-> Checking build tools and dependencies..."

    for cmd in cmake pkg-config gcc openssl kscreen-doctor pactl; do
        if ! command -v "$cmd" &>/dev/null; then
            missing+=("$cmd")
        fi
    done

    # Check pkg-config packages
    for pkg in freerdp3 winpr3; do
        if ! pkg-config --exists "$pkg" 2>/dev/null; then
            missing+=("pkg-config:$pkg")
        fi
    done

    if [ ${#missing[@]} -gt 0 ]; then
        echo -e "\n[WARNING] Some dependencies might be missing: ${missing[*]}"
        echo "Please install prerequisites before building:"
        if command -v pacman &>/dev/null; then
            echo "  Arch/EndeavourOS: sudo pacman -S --needed base-devel cmake extra-cmake-modules pkgconf qt6-base kguiaddons kpipewire freerdp libxkbcommon libei pam openssl libpulse libkscreen ffmpeg"
        elif command -v dnf &>/dev/null; then
            echo "  Fedora:           sudo dnf install cmake extra-cmake-modules gcc-c++ qt6-qtbase-devel kf6-kguiaddons-devel kpipewire-devel freerdp-devel libwinpr-devel libxkbcommon-devel libei-devel pam-devel openssl-devel openssl pulseaudio-libs-devel libkscreen-devel libkscreen pulseaudio-utils libavcodec-free-devel libavutil-free-devel"
        elif command -v apt-get &>/dev/null; then
            echo "  Ubuntu/Debian:    sudo apt-get install build-essential cmake extra-cmake-modules qt6-base-dev libkf6guiaddons-dev libkpipewire-dev freerdp3-dev libwinpr3-dev libxkbcommon-dev libei-dev libpam0g-dev libssl-dev openssl libpulse-dev libkscreen-dev libkscreen-bin libavcodec-dev libavutil-dev pulseaudio-utils"
        elif command -v zypper &>/dev/null; then
            echo "  openSUSE:         sudo zypper install cmake kf6-extra-cmake-modules gcc-c++ pkgconf-pkg-config qt6-base-devel kf6-kguiaddons-devel kpipewire6-devel freerdp-devel winpr-devel libxkbcommon-devel libei-devel pam-devel libopenssl-devel openssl libpulse-devel libkscreen6-devel libkscreen6-plugin pulseaudio-utils 'pkgconfig(libavcodec)' 'pkgconfig(libavutil)'"
        fi
        echo ""
        read -r -p "Do you want to continue anyway? [y/N] " response
        if [[ ! "$response" =~ ^([yY][eE][sS]|[yY])$ ]]; then
            exit 1
        fi
    else
        echo "   All core tools found."
    fi
}

check_dependencies

# 2. Build the project
echo -e "\n-> Building wayrdp..."
cd "${SCRIPT_DIR}"
mkdir -p build
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

if [ ! -f "build/wayrdp" ]; then
    echo "[ERROR] Compilation failed: build/wayrdp not found."
    exit 1
fi
echo "   Build completed successfully."

# 3. Install binary to ~/.local/bin
echo -e "\n-> Installing executable to ${BIN_INSTALL_DIR}..."
mkdir -p "${BIN_INSTALL_DIR}"
install -m 755 build/wayrdp "${BIN_INSTALL_DIR}/wayrdp"
echo "   Installed ${BIN_INSTALL_DIR}/wayrdp"

# 4. Install configuration file if not already present
if [ ! -f "${CONFIG_FILE}" ]; then
    echo -e "\n-> Initializing default configuration at ${CONFIG_FILE}..."
    mkdir -p "$(dirname "${CONFIG_FILE}")"
    if [ -f "${HOME}/.config/kde-virtual-rdp.env" ]; then
        cp "${HOME}/.config/kde-virtual-rdp.env" "${CONFIG_FILE}"
        echo "   Migrated existing configuration from ~/.config/kde-virtual-rdp.env to ${CONFIG_FILE}"
    elif [ -f "${SCRIPT_DIR}/wayrdp.env.example" ]; then
        cp "${SCRIPT_DIR}/wayrdp.env.example" "${CONFIG_FILE}"
    else
        cat << 'EOF' > "${CONFIG_FILE}"
# Server listening port (default: 3390, keeps 3389 free for official KRdp)
RDP_PORT=3390

# Fixed RDP password (strongly recommended for Windows mstsc client compatibility)
# Setting RDP_PASSWORD enables native Network Level Authentication (NLA) for mstsc clients.
# Leave commented out to authenticate using system PAM password via TLS.
# RDP_PASSWORD=your_secure_password

# Desktop Audio Redirection (1 = enabled, 0 = disabled)
RDP_AUDIO=1

# Audio Volume Headroom Scaling (default: 1.0)
RDP_AUDIO_VOLUME=1.0

# Windows Client Scroll Multiplier (default: 0.5 to normalize 120-unit detent scrolling)
RDP_WINDOWS_SCROLL_SCALE=0.5

# Hardware Video Encoder Backend (vaapi, nvenc, x264)
RDP_ENCODER=vaapi

# Video Codec Profile (h264_main, h264_baseline)
RDP_CODEC=h264_main

# Video Encoding Quality (30 to 100)
RDP_QUALITY=95

# Hardware Encoder Latency & Pipeline Preference (speed, quality, size)
RDP_ENCODER_PREFERENCE=speed
EOF
    fi
    chmod 600 "${CONFIG_FILE}"
    echo "   Created ${CONFIG_FILE} (edit this file to change port or credentials)."
else
    echo "   Found existing configuration at ${CONFIG_FILE} (preserved)."
fi

# 5. Install systemd user service
echo -e "\n-> Setting up systemd user service..."
mkdir -p "${SYSTEMD_USER_DIR}"
cp "${SCRIPT_DIR}/wayrdp.service" "${SYSTEMD_USER_DIR}/wayrdp.service"
systemctl --user daemon-reload
echo "   Installed ${SYSTEMD_USER_DIR}/wayrdp.service"

# 6. Summary and service enable instructions
echo -e "\n=== Installation Complete! ==="
echo "You can now manage the server with systemd:"
echo "  • Start server:   systemctl --user start wayrdp"
echo "  • Enable on boot: systemctl --user enable wayrdp"
echo "  • Check status:   systemctl --user status wayrdp"
echo "  • View live logs: journalctl --user -u wayrdp -f"
echo "  • Stop server:    systemctl --user stop wayrdp"
echo ""
echo "Configuration file: ${CONFIG_FILE}"
echo "Server Port:        3390 (Default, official KRdp uses 3389)"
echo ""
