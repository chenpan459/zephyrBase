#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Guard the first application-layer dependency boundaries."""
from pathlib import Path
import sys


ROOT = Path(__file__).resolve().parents[1] / "src"


RULES = {
    "foc/foc_adc.c": ("zephyr/", "ecat_mailbox", "ecat_ota", "ecat_lan9252"),
    "foc/foc_control.c": ("zephyr/", "ecat_mailbox", "ecat_ota", "ecat_lan9252"),
    "foc/foc_position.c": ("zephyr/", "ecat_mailbox", "ecat_ota", "ecat_lan9252"),
    "ethercat/ecat_cia402.c": ("ecat_lan9252", "ecat_ota"),
    "ethercat/ecat_pdo.c": ("ecat_lan9252", "ecat_ota"),
    "ethercat/ecat_al.c": ("ecat_lan9252", "ecat_ota"),
    "ethercat/ecat_dc.c": ("ecat_lan9252", "ecat_ota"),
    "ota/ecat_ota.c": ("ecat_lan9252", "zephyr/"),
}


def main():
    errors = []
    for relative, forbidden in RULES.items():
        paths = [ROOT / relative] if (ROOT / relative).is_file() else sorted((ROOT / relative).glob("*.[ch]"))
        for path in paths:
            text = path.read_text(encoding="utf-8")
            for token in forbidden:
                if token in text:
                    errors.append(f"{path.relative_to(ROOT)} must not depend on {token}")

    lan9252 = (ROOT / "ethercat/ecat_lan9252.c").read_text(encoding="utf-8")
    if "ecat_ota_zephyr.h" in lan9252:
        errors.append("ethercat/ecat_lan9252.c must use runtime hooks, not OTA headers")
    if "struct ecat_runtime_hooks" not in lan9252:
        errors.append("ethercat/ecat_lan9252.c must retain the runtime hook boundary")

    if errors:
        print("architecture dependency violations:", file=sys.stderr)
        print("\n".join(f"- {error}" for error in errors), file=sys.stderr)
        return 1
    print("architecture dependency boundaries: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
