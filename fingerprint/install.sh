#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FW_DIR="/lib/firmware/qcom/sc8280xp/HUAWEI/gaokun3"
install -m 0644 /home/luo/gaokun/fingerprint/fw/out/firmware/fingerpr.mbn "$FW_DIR/fingerpr.mbn"
install -m 0644 /home/luo/gaokun/fingerprint/fw/out/firmware/gaokun3-goodix-cfg.bin "$FW_DIR/gaokun3-goodix-cfg.bin"

install -m 0755 "$SCRIPT_DIR/gk3-fp-test" /usr/local/bin/gk3-fp-test
install -m 0755 "$SCRIPT_DIR/gk3-fprintd" /usr/local/bin/gk3-fprintd

mkdir -p /etc/systemd/system/fprintd.service.d
install -m 0644 "$SCRIPT_DIR/fprintd-override.conf" /etc/systemd/system/fprintd.service.d/override.conf
systemctl daemon-reload

dpkg -i /home/luo/gaokun/deb/linux-image-gaokun3-7.2.15-stylus_7.2.15~gaokun3~stylus+~4_arm64.deb
echo "Installation complete (no reboot performed)."
