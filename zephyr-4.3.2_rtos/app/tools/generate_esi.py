#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""生成固定 PDO 的 ESI 初稿和共用身份头；不推测板级 SII/PDI 配置。"""
import argparse
from pathlib import Path
import xml.etree.ElementTree as ET

RX = [(0x6040, 16, "UINT", "Controlword"), (0x6060, 8, "SINT", "Mode"),
      (0, 8, None, None), (0x607A, 32, "DINT", "Target position"),
      (0x60FF, 32, "DINT", "Target velocity"), (0x6071, 16, "INT", "Target torque"),
      (0x6072, 16, "UINT", "Max torque")]
TX = [(0x6041, 16, "UINT", "Statusword"), (0x6061, 8, "SINT", "Mode display"),
      (0, 8, None, None), (0x6064, 32, "DINT", "Position actual"),
      (0x606C, 32, "DINT", "Velocity actual"), (0x6077, 16, "INT", "Torque actual"),
      (0x603F, 16, "UINT", "Error code")]


def uint32(value):
    number = int(value, 0)
    if not 0 <= number <= 0xFFFFFFFF:
        raise argparse.ArgumentTypeError("identity must fit in uint32")
    return number


def add(parent, name, text=None, **attributes):
    child = ET.SubElement(parent, name, attributes)
    if text is not None:
        child.text = str(text)
    return child


def create_esi(vendor, product, revision, name="Seagull FOC", *, foe=False, eoe=False, dc=False):
    if not 0 < vendor <= 0xFFFFFFFF or not 0 < product <= 0xFFFFFFFF:
        raise ValueError("provide the actual nonzero vendor and product identifiers")
    if not 0 <= revision <= 0xFFFFFFFF:
        raise ValueError("revision must fit in uint32")
    root = ET.Element("EtherCATInfo", Version="1.6")
    root.append(ET.Comment("Integration draft: validate against the ETG ESI schema and actual SII."))
    manufacturer = add(root, "Vendor")
    add(manufacturer, "Id", f"#x{vendor:08X}")
    add(manufacturer, "Name", name)
    descriptions = add(root, "Descriptions")
    group = add(add(descriptions, "Groups"), "Group")
    add(group, "Type", "SeagullFOC")
    add(group, "Name", name, LcId="1033")
    device = add(add(descriptions, "Devices"), "Device", Physics="YY")
    add(device, "Type", "SeagullFOC", ProductCode=f"#x{product:08X}", RevisionNo=f"#x{revision:08X}")
    add(device, "Name", name, LcId="1033")
    add(device, "GroupType", "SeagullFOC")
    profile = add(device, "Profile")
    add(profile, "ProfileNo", 402)
    for function in ("Outputs", "Inputs", "MBoxState"):
        add(device, "Fmmu", function)
    for address, control, size, function in [(0x1200, 0x26, 128, "MBoxOut"),
                                            (0x1300, 0x22, 128, "MBoxIn"),
                                            (0x1000, 0x64, 16, "Outputs"),
                                            (0x1030, 0x20, 16, "Inputs")]:
        add(device, "Sm", function, StartAddress=f"#x{address:04X}",
            ControlByte=f"#x{control:02X}", DefaultSize=str(size), Enable="1")
    for tag, index, sm, entries in [("RxPdo", 0x1600, 2, RX), ("TxPdo", 0x1A00, 3, TX)]:
        pdo = add(device, tag, Fixed="1", Mandatory="1", Sm=str(sm))
        add(pdo, "Index", f"#x{index:04X}")
        add(pdo, "Name", tag)
        for entry_index, bits, datatype, entry_name in entries:
            entry = add(pdo, "Entry")
            add(entry, "Index", f"#x{entry_index:04X}")
            add(entry, "SubIndex", 0)
            add(entry, "BitLen", bits)
            if datatype is not None:
                add(entry, "Name", entry_name)
                add(entry, "DataType", datatype)
    mailbox = add(device, "Mailbox", DataLinkLayer="1")
    if eoe:
        add(mailbox, "EoE")
    add(mailbox, "CoE", SdoInfo="1", PdoAssign="0", PdoConfig="0",
        PdoUpload="1", CompleteAccess="0", SegmentedSdo="1")
    if foe:
        add(mailbox, "FoE")
    synchronization = add(device, "Dc")
    for mode_name, activation in [("FreeRun", "#x0000")] + ([("DC Sync0", "#x0300")] if dc else []):
        mode = add(synchronization, "OpMode")
        add(mode, "Name", mode_name)
        add(mode, "AssignActivate", activation)
        if activation != "#x0000":
            add(mode, "CycleTimeSync0", 0, Factor="1")
    return ET.ElementTree(root)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vendor-id", required=True, type=uint32)
    parser.add_argument("--product-code", required=True, type=uint32)
    parser.add_argument("--revision", required=True, type=uint32)
    parser.add_argument("--serial-number", default=0, type=uint32)
    parser.add_argument("--name", default="Seagull FOC")
    parser.add_argument("--foe", action="store_true")
    parser.add_argument("--eoe", action="store_true")
    parser.add_argument("--dc", action="store_true")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        tree = create_esi(args.vendor_id, args.product_code, args.revision, args.name,
                          foe=args.foe, eoe=args.eoe, dc=args.dc)
    except ValueError as error:
        parser.error(str(error))
    args.output.mkdir(parents=True, exist_ok=True)
    xml = args.output / "SeagullFOC.xml"
    header = args.output / "ecat_identity_generated.h"
    if xml.exists() or header.exists():
        parser.error("generated target already exists; choose a new output directory")
    ET.indent(tree, space="  ")
    with xml.open("xb") as stream:
        tree.write(stream, encoding="utf-8", xml_declaration=True)
    with header.open("x", encoding="utf-8") as stream:
        stream.write("/* Generated EtherCAT identity; include in board configuration. */\n"
                     "#ifndef ECAT_IDENTITY_GENERATED_H_\n#define ECAT_IDENTITY_GENERATED_H_\n")
        for label, value in [("VENDOR_ID", args.vendor_id), ("PRODUCT_CODE", args.product_code),
                             ("REVISION", args.revision), ("SERIAL_NUMBER", args.serial_number)]:
            stream.write(f"#define ECAT_{label} 0x{value:08X}U\n")
        stream.write("#endif\n")
    print(xml)
    print(header)


if __name__ == "__main__":
    main()
