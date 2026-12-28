#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""使用仓库 imgtool 签名；生成公开信任配置及 FoE 激活/确认记录。"""
import argparse
import hashlib
import json
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

sys.dont_write_bytecode = True


def uint32(value):
    number = int(value, 0)
    if not 0 <= number <= 0xFFFFFFFF:
        raise argparse.ArgumentTypeError("数值必须在 uint32 范围内")
    return number


def write_new(path, data):
    # 拒绝覆盖已有镜像、密钥配置或控制文件。
    with Path(path).open("xb") as stream:
        stream.write(data)


def public_material(public, args, boot_version):
    from cryptography.hazmat.primitives import serialization

    der = public.public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    raw = public.public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    key_hash = hashlib.sha256(der).digest()
    def array(value):
        return ", ".join(f"0x{x:02x}" for x in value)
    header = (
        "/* Generated public configuration. Contains no private key. */\n"
        "#ifndef ECAT_OTA_TRUST_H_\n#define ECAT_OTA_TRUST_H_\n"
        '#include "ecat_ota_image.h"\n'
        "static const struct ecat_ota_policy ecat_ota_trust_policy = {\n"
        f"  .vendor = {args.vendor}U, .product = {args.product}U, .hardware = {args.hardware}U,\n"
        f"  .boot_version = {boot_version}U, .parameter_abi = {args.parameter_abi}U,\n"
        f"  .security_floor = {args.security_floor}U,\n"
        f"  .layout = {args.layout}U,\n"
        f"  .public_key = {{{array(raw)}}},\n  .key_hash = {{{array(key_hash)}}},\n"
        "};\n#endif\n"
    ).encode()
    return header, der


def trust(args):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    data = args.public_key.read_bytes()
    key = (serialization.load_pem_public_key(data) if data.startswith(b"-----BEGIN")
           else serialization.load_der_public_key(data))
    if not isinstance(key, ec.EllipticCurvePublicKey) or key.curve.name != "secp256r1":
        raise ValueError("需要 P-256 公钥，不接受私钥文件")
    if args.vendor == 0 or args.product == 0:
        raise ValueError("厂商和产品不能为零")
    if args.trust_header.resolve() == args.public_der.resolve() or any(
            p.exists() for p in (args.trust_header, args.public_der)):
        raise ValueError("输出路径须互不相同且尚不存在")
    header, der = public_material(key, args, args.boot_version)
    write_new(args.trust_header, header)
    write_new(args.public_der, der)
    print("已从公钥生成初始设备策略；不需要先构建应用镜像。")


def sign(args):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    key = serialization.load_pem_private_key(args.key.read_bytes(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        raise ValueError("首期只支持 ECDSA P-256 私钥")
    if args.vendor == 0 or args.product == 0 or args.counter < args.security_floor:
        raise ValueError("厂商、产品不可为零；镜像计数不能低于安全下限")
    header, der = public_material(key.public_key(), args, args.min_boot)
    outputs = [args.output, args.trust_header, args.public_der]
    if len({p.resolve() for p in outputs}) != len(outputs) or any(p.exists() for p in outputs):
        raise ValueError("输出路径必须互不相同且尚不存在")
    if args.header_size < 32 or args.slot_size <= 4096 or args.slot_size % 512:
        raise ValueError("镜像头或槽大小不满足约束")
    payload = args.input.read_bytes()
    if not args.pad_header and (len(payload) < args.header_size or any(payload[:args.header_size])):
        raise ValueError("输入须带有全零预留头；普通裸文件请显式使用 --pad-header")
    metadata = struct.pack("<4sHH6I", b"ECAT", 2 if args.layout else 1,
                           36 if args.layout else 32, args.vendor, args.product,
                           args.hardware, args.min_boot, args.counter, args.parameter_abi)
    if args.layout:
        metadata += struct.pack("<I", args.layout)
    imgtool = Path(__file__).resolve().parents[2] / "bootloader/mcuboot/scripts/imgtool.py"
    with tempfile.TemporaryDirectory(prefix="ecat-ota-sign-") as directory:
        signed = Path(directory) / "app.signed.bin"
        command = [sys.executable, "-B", str(imgtool), "sign", "--key", str(args.key),
                   "--align", "4", "--max-align", "8", "--max-sectors", "3",
                   "--header-size", str(args.header_size), "--slot-size", str(args.slot_size),
                   "--version", args.version, "--security-counter", str(args.counter),
                   "--custom-tlv", "0xa0", "0x" + metadata.hex()]
        if args.pad_header:
            command.append("--pad-header")
        command += [str(args.input), str(signed)]
        subprocess.run(command, check=True)
        data = signed.read_bytes()
    if len(data) > args.slot_size - 4096:
        raise ValueError("签名镜像侵入本模块预留的 4096 字节 trailer 区")
    write_new(args.output, data)
    write_new(args.trust_header, header)
    write_new(args.public_der, der)
    print(f"已生成签名镜像（{len(data)} 字节）、公开策略头文件和 DER 公钥。")


def control(args):
    status = json.loads(args.status.read_text())
    expected = "VALIDATED" if args.action == "activate" else "TEST_BOOT"
    if status.get("state") != expected or not status.get("locked"):
        raise ValueError(f"操作要求设备为 {expected} 且维护锁已生效")
    digest = bytes.fromhex(status["digest"])
    if len(digest) != 32 or not any(digest):
        raise ValueError("无效的已验证镜像标识")
    fields = [status[name] for name in ("session", "vendor", "product", "serial")]
    if any(type(x) is not int or not 0 <= x <= 0xFFFFFFFF for x in fields) or fields[0] == 0:
        raise ValueError("设备身份/会话超出范围")
    magic = b"OTA1" if args.action == "activate" else b"OTC1"
    write_new(args.output, struct.pack("<4s4I32s", magic, *fields, digest))
    print(f"已生成 {args.action} 请求；仅适用于状态文件对应的设备、会话和镜像。")


def check_trust(args):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    key = serialization.load_pem_private_key(args.key.read_bytes(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        raise ValueError("Bootloader 必须使用 P-256 签名密钥")
    public = key.public_key()
    expected = {
        "public_key": public.public_bytes(serialization.Encoding.X962,
                                           serialization.PublicFormat.UncompressedPoint),
        "key_hash": hashlib.sha256(public.public_bytes(serialization.Encoding.DER,
                                 serialization.PublicFormat.SubjectPublicKeyInfo)).digest(),
    }
    header = args.trust_header.read_text()
    layouts = re.findall(r"\.layout\s*=\s*(0x[0-9a-fA-F]+|[0-9]+)U?", header)
    actual_layout = int(layouts[0], 0) if len(layouts) == 1 else 0
    if len(layouts) > 1 or actual_layout != args.layout:
        raise ValueError("Bootloader 与公钥策略的 Flash 布局不一致")
    for field, value in expected.items():
        matches = re.findall(r"\." + field + r"\s*=\s*\{([^}]+)\}", header)
        if len(matches) != 1:
            raise ValueError(f"策略字段 {field} 缺失或重复")
        actual = bytes(int(part.strip(), 0) for part in matches[0].split(",") if part.strip())
        if actual != value:
            raise ValueError(f"Bootloader 密钥与 {field} 不一致")
    print("Bootloader 与 OTA 公钥一致。")


def signed_layout(data):
    if len(data) < 32 or struct.unpack_from("<I", data)[0] != 0x96F3B83D:
        raise ValueError("不是 MCUboot 镜像")
    head, protected, body = struct.unpack_from("<HHI", data, 8)
    start, end = head + body, head + body + protected
    if protected < 4 or end > len(data) or struct.unpack_from("<HH", data, start) != (0x6908, protected):
        raise ValueError("缺少有效的受保护策略区域")
    offset, layout = start + 4, None
    while offset < end:
        if end - offset < 4:
            raise ValueError("TLV 截断")
        tag, size = struct.unpack_from("<HH", data, offset)
        offset += 4
        if size > end - offset:
            raise ValueError("TLV 越界")
        if tag == 0xA0:
            if layout is not None or size not in (32, 36):
                raise ValueError("重复或不支持的策略")
            magic, version, declared = struct.unpack_from("<4sHH", data, offset)
            if magic != b"ECAT" or declared != size or version != (2 if size == 36 else 1):
                raise ValueError("策略版本错误")
            layout = struct.unpack_from("<I", data, offset + 32)[0] if size == 36 else 0
        offset += size
    if layout is None:
        raise ValueError("镜像没有设备策略")
    return layout


def download(args):
    status = json.loads(args.status.read_text())
    if not status.get("persistent") or status.get("trial"):
        raise ValueError("设备未启用持久化，或仍处于试运行")
    if status.get("state") not in ("IDLE", "RESUMABLE", "FAILED", "ABORTED", "CONFIRMED", "VALIDATED"):
        raise ValueError("设备尚未完成恢复/暂停/校验，请重新查询")
    if status.get("busy", False):
        raise ValueError("设备仍有未完成的 Flash 工作，请等待稳定检查点")
    data = args.image.read_bytes()
    if not data or len(data) > status["capacity"] or signed_layout(data) != status["layout"]:
        raise ValueError("镜像长度或签名策略中的 Flash 布局不匹配")
    full_hash = hashlib.sha256(data).digest()
    offset = status["checkpoint"] if args.resume else 0
    if type(offset) is not int or not 0 <= offset <= len(data):
        raise ValueError("续传偏移越界")
    prefix = hashlib.sha256(data[:offset]).digest()
    if args.resume:
        if (status["state"] not in ("RESUMABLE", "VALIDATED") and not
                (status["state"] == "FAILED" and status.get("resume_available"))) or \
                status["total"] != len(data) or \
                status["file_hash"] != full_hash.hex() or status["prefix_hash"] != prefix.hex():
            raise ValueError("本地文件与设备持久化检查点不一致")
    fields = [1] + [status[name] for name in ("session", "vendor", "product", "hardware", "serial")] + [len(data)]
    if any(type(v) is not int or not 0 <= v <= 0xFFFFFFFF for v in fields) or fields[1] == 0:
        raise ValueError("设备身份/会话无效")
    paths = [args.request, args.payload]
    if paths[0].resolve() == paths[1].resolve() or any(p.exists() for p in paths):
        raise ValueError("请求和负载输出路径必须互不相同且不存在")
    request = struct.pack("<4s7I32s3I32s", b"OTD1", *fields, full_hash,
                          status["layout"], int(args.resume), offset, prefix)
    write_new(args.request, request)
    write_new(args.payload, data[offset:])
    print(f"已生成 download.req（108 字节）及从 {offset} 开始的负载（{len(data)-offset} 字节）。")
    print("先下载请求并等待 READY，再发送负载；若状态为 VALIDATED，可直接执行激活流程。")


def decode_audit(data):
    if len(data) < 32 or data[:8] != b"OTAAUD1\0":
        raise ValueError("无效的审计导出头")
    record_size, bank_size, last, scanned_torn, scanned_corrupt = struct.unpack_from("<IIQII", data, 8)
    if record_size != 256 or bank_size < 512 or bank_size % 256 or len(data) != 32 + 2 * bank_size:
        raise ValueError("审计文件长度或记录大小错误")
    records, raw_records = {}, {}
    torn = corrupt = duplicates = 0
    names = ["INVALID", "BEGIN", "CHECKPOINT", "RESUME", "VALIDATED", "ACTIVATE_INTENT",
             "PENDING", "TEST_BOOT", "CONFIRMED", "ABORT", "FAILURE", "BOOT_OLD", "RELEASE",
             "BOOT", "CONFIRM_INTENT"]
    for start in range(32, len(data), 256):
        block = data[start:start+256]
        if block == b"\xff" * 256:
            continue
        if block[248:] != b"OTACOMM1":
            torn += 1
            continue
        if zlib.crc32(block[:244]) != struct.unpack_from("<I", block, 244)[0]:
            corrupt += 1
            continue
        if block[:8] != b"OTAJ\x01\x00\x00\x01":
            raise ValueError("存在不支持的已提交日志格式")
        seq = struct.unpack_from("<Q", block, 8)[0]
        if seq == 0 or seq > last:
            raise ValueError("序号超出导出快照")
        if seq in raw_records:
            if block != raw_records[seq]:
                raise ValueError("同一序号存在不同内容，日志不一致")
            duplicates += 1
            continue
        raw_records[seq] = block
        values = struct.unpack_from("<10I", block, 16)
        event, phase, vendor, product, hardware, serial, layout, session, total, checkpoint = values
        records[seq] = {"sequence": seq, "event": names[event] if event < len(names) else str(event),
                        "phase": phase, "vendor": vendor, "product": product, "hardware": hardware,
                        "serial": serial, "layout": layout, "session": session, "total": total,
                        "checkpoint": checkpoint, "file_hash": block[56:88].hex(),
                        "prefix_hash": block[88:120].hex(), "image_digest": block[120:152].hex(),
                        "previous_digest": block[152:184].hex(),
                        "version": list(struct.unpack_from("<4I", block, 184)),
                        "security_counter": struct.unpack_from("<I", block, 200)[0],
                        "error": struct.unpack_from("<i", block, 204)[0],
                        "uptime_ms": struct.unpack_from("<Q", block, 208)[0],
                        "flags": struct.unpack_from("<I", block, 216)[0]}
    keys = sorted(records)
    gaps = [[a + 1, b - 1] for a, b in zip(keys, keys[1:]) if b > a + 1]
    return {"format": 1, "bank_size": bank_size, "last_sequence": last,
            "retained_first": keys[0] if keys else None,
            "truncated_history": bool(keys and keys[0] > 1), "sequence_gaps": gaps,
            "torn_records": torn, "corrupt_records": corrupt, "duplicate_anchors": duplicates,
            "boot_scan_torn": scanned_torn, "boot_scan_corrupt": scanned_corrupt,
            "records": [records[k] for k in keys]}


def audit(args):
    decoded = decode_audit(args.input.read_bytes())
    write_new(args.output, (json.dumps(decoded, ensure_ascii=False, indent=2) + "\n").encode())
    print(f"已导出 {len(decoded['records'])} 条持久化记录；损坏 {decoded['corrupt_records']}、"
          f"半写入 {decoded['torn_records']}、重复锚点 {decoded['duplicate_anchors']}。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    signing = commands.add_parser("sign")
    for name in ("input", "key", "output", "trust-header", "public-der"):
        signing.add_argument("--" + name, type=Path, required=True)
    signing.add_argument("--version", required=True)
    for name in ("vendor", "product", "hardware", "min-boot", "counter", "parameter-abi"):
        signing.add_argument("--" + name, type=uint32, required=True)
    signing.add_argument("--security-floor", type=uint32, default=0)
    signing.add_argument("--header-size", type=uint32, default=512)
    signing.add_argument("--slot-size", type=uint32, default=384 * 1024)
    signing.add_argument("--pad-header", action="store_true")
    signing.add_argument("--layout", type=uint32, default=0)
    signing.set_defaults(run=sign)
    activation = commands.add_parser("control")
    activation.add_argument("--action", choices=("activate", "confirm"), required=True)
    activation.add_argument("--status", type=Path, required=True)
    activation.add_argument("--output", type=Path, required=True)
    activation.set_defaults(run=control)
    checking = commands.add_parser("check-trust")
    checking.add_argument("--key", type=Path, required=True)
    checking.add_argument("--trust-header", type=Path, required=True)
    checking.add_argument("--layout", type=uint32, default=0)
    checking.set_defaults(run=check_trust)
    initial = commands.add_parser("trust")
    for name in ("public-key", "trust-header", "public-der"):
        initial.add_argument("--" + name, type=Path, required=True)
    for name in ("vendor", "product", "hardware", "boot-version", "parameter-abi"):
        initial.add_argument("--" + name, type=uint32, required=True)
    initial.add_argument("--security-floor", type=uint32, default=0)
    initial.add_argument("--layout", type=uint32, default=0)
    initial.set_defaults(run=trust)
    preparing = commands.add_parser("download")
    for name in ("status", "image", "request", "payload"):
        preparing.add_argument("--" + name, type=Path, required=True)
    preparing.add_argument("--resume", action="store_true")
    preparing.set_defaults(run=download)
    auditing = commands.add_parser("audit")
    auditing.add_argument("--input", type=Path, required=True)
    auditing.add_argument("--output", type=Path, required=True)
    auditing.set_defaults(run=audit)
    args = parser.parse_args()
    try:
        args.run(args)
    except (ValueError, OSError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"错误：{error}\n")


if __name__ == "__main__":
    main()
