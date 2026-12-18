#!/usr/bin/env bash
# LinkG upgrade package builder - run from any directory.
set -euo pipefail
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
exec python3 - "$SCRIPT_DIR" <<'PY'
import gzip
import hashlib
import json
import os
import re
import shutil
import stat
import struct
import sys
import tarfile
import tempfile
from pathlib import Path

try:
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
except ImportError as exc:
    raise SystemExit("缺少 Python cryptography 库，请安装 python3-cryptography") from exc

UPGRADE_MAGIC = b"LINKGUPG"
UPGRADE_FORMAT_VERSION = 1
UPGRADE_HEADER = struct.Struct("<8sI12sQ")
UPGRADE_TAG_SIZE = 16
UPLOAD_MAX_SIZE = 64 * 1024 * 1024


def encrypt_archive(source_path, output_stream):
    key = UPGRADE_KEY_PATH.read_bytes()
    if len(key) != 32:
        raise ValueError("升级密钥长度必须为32字节")
    if source_path.stat().st_size > UPLOAD_MAX_SIZE - UPGRADE_HEADER.size - UPGRADE_TAG_SIZE:
        raise ValueError("加密升级包超过现有 CGI 64 MiB 上限")
    plaintext = source_path.read_bytes()
    nonce = os.urandom(12)
    header = UPGRADE_HEADER.pack(
        UPGRADE_MAGIC, UPGRADE_FORMAT_VERSION, nonce, len(plaintext))
    ciphertext = AESGCM(key).encrypt(nonce, plaintext, header)
    output_stream.write(header)
    output_stream.write(ciphertext)


root = Path(sys.argv[1]).resolve()

# 产品升级加密密钥，与打包脚本位于同一目录
UPGRADE_KEY_PATH = root / "upgrade.key"

if not UPGRADE_KEY_PATH.is_file():
    raise SystemExit("缺少升级加密密钥: " + str(UPGRADE_KEY_PATH))

version_path = root.parent / "VERSION"
if not version_path.is_file():
    raise SystemExit("缺少仓库根目录 VERSION: " + str(version_path))
    
raw_version = version_path.read_text(encoding="utf-8").strip()
match = re.fullmatch(r"[Vv]([0-9]+\.[0-9]+\.[0-9]+)", raw_version)
if match is None:
    raise SystemExit("VERSION 格式错误，预期 V1.0.0，实际: " + repr(raw_version))
package_version = "v" + match.group(1)
outdir = root / "output"
archive_path = outdir / ("linkg-upgrade-" + package_version + ".lgu")
required = (
    "app/bin/linkg",
    "app/bin/qdloader",
    "app/modules/linkg_fast_nat.ko",
    "app/modules/plat_1105.ko",
    "app/modules/tun.ko",
    "app/modules/wifi_1105.ko",
    "www/index.html",
    "www/cgi-bin/cmain",
    "www/cgi-bin/upgrade",
    "www/version.json",
)
executables = ("app/bin/linkg", "app/bin/qdloader", "www/cgi-bin/cmain", "www/cgi-bin/upgrade")


def hash_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def walk(root_path):
    return sorted(root_path.rglob("*"), key=lambda p: p.relative_to(root_path).as_posix())


def check_name(relative):
    if any(c in relative for c in "\n\r\t"):
        raise ValueError("控制字符不能出现在升级包路径: " + repr(relative))
    name = relative.rsplit("/", 1)[-1]
    if name.endswith((".swp", ".tmp", "~")) or ".bak" in name or name in (".DS_Store", "Thumbs.db"):
        raise ValueError("请移除临时/备份文件: " + relative)
    if relative.startswith(("app/", "www/")) and name.lower().endswith("_fbf.bin"):
        raise ValueError("5G FBF 固件只能位于 cellular/，禁止随 App/Web 安装: " + relative)
    if relative == "app/bin/linkg_watchdog.sh":
        raise ValueError("旧版 linkg_watchdog.sh 与 Supervisor 冲突，请从升级内容移除")


def check_tree(staging):
    entries = walk(staging)
    for path in entries:
        relative = path.relative_to(staging).as_posix()
        check_name(relative)
        if path.is_symlink():
            target = os.readlink(path)
            if os.path.isabs(target) or any(c in target for c in "\n\r\t"):
                raise ValueError("不允许绝对路径或非法符号链接: " + relative)
            resolved = path.resolve(strict=True)
            area_root = staging / relative.split("/", 1)[0]
            try:
                resolved.relative_to(area_root)
            except ValueError as exc:
                raise ValueError("符号链接不能跨安装根目录: " + relative) from exc
            if not resolved.is_file():
                raise ValueError("符号链接必须指向包内普通文件: " + relative)
        elif path.is_file() or path.is_dir():
            pass
        else:
            raise ValueError("不允许特殊文件: " + relative)
    return entries


def normalize_flat_group(directory, file_mode, required_suffix=None):
    if directory.is_symlink() or not directory.is_dir():
        raise SystemExit("缺少必需普通目录: " + str(directory))

    directory.chmod(0o755)
    for path in directory.iterdir():
        relative = path.relative_to(directory).as_posix()
        if path.is_symlink() or not path.is_file():
            raise SystemExit("目录只允许一级普通文件: " + str(directory / relative))
        if required_suffix is not None and path.suffix != required_suffix:
            raise SystemExit("modules目录只允许.ko文件: " + str(directory / relative))
        path.chmod(file_mode)


with tempfile.TemporaryDirectory(prefix="linkg-upgrade-build-") as temp_dir:
    staging = Path(temp_dir) / "package"
    staging.mkdir()
    for section in ("app", "www"):
        source = root / section
        if not source.is_dir():
            raise SystemExit("缺少必需目录: " + str(source))
        shutil.copytree(source, staging / section, symlinks=True)

    normalize_flat_group(staging / "app" / "bin", 0o755)
    normalize_flat_group(staging / "app" / "modules", 0o644, ".ko")

    kernel_image = root / "kernel" / "boot.img"
    if kernel_image.exists():
        if kernel_image.is_symlink() or not kernel_image.is_file():
            raise SystemExit("kernel/boot.img 必须是普通文件")
        (staging / "kernel").mkdir()
        shutil.copy2(kernel_image, staging / "kernel" / "boot.img")

    # Optional modem firmware is an upgrade-only resource, never part of app/.
    cellular_source = root / "cellular"
    cellular_version = None
    if cellular_source.exists() or cellular_source.is_symlink():
        if cellular_source.is_symlink() or not cellular_source.is_dir():
            raise SystemExit("cellular 必须是普通目录")
        if {path.name for path in cellular_source.iterdir()} != {"firmware_fbf.bin", "firmware.json"}:
            raise SystemExit("cellular 目录必须且只能包含 firmware_fbf.bin 和 firmware.json")
        firmware = cellular_source / "firmware_fbf.bin"
        metadata = cellular_source / "firmware.json"
        for path in (firmware, metadata):
            if path.is_symlink() or not path.is_file() or path.stat().st_size == 0:
                raise SystemExit("cellular 文件必须是非空普通文件: " + str(path))
        if metadata.stat().st_size > 4096:
            raise SystemExit("cellular/firmware.json 超过 4 KiB 限制")

        def unique_cellular_keys(pairs):
            result = {}
            for key, value in pairs:
                if key in result:
                    raise ValueError("firmware.json 包含重复键: " + key)
                result[key] = value
            return result

        try:
            cellular = json.loads(metadata.read_text(encoding="utf-8"),
                                  object_pairs_hook=unique_cellular_keys)
        except (UnicodeError, ValueError) as exc:
            raise SystemExit("cellular/firmware.json 格式错误: " + str(exc)) from exc
        if (not isinstance(cellular, dict) or set(cellular) != {"model", "version"}
                or cellular["model"] != "RG255AA-CN"
                or not isinstance(cellular["version"], str)
                or re.fullmatch(r"RG255AACN[A-Za-z0-9_.-]{1,119}", cellular["version"]) is None):
            raise SystemExit("cellular/firmware.json 型号或目标版本无效")

        cellular_target = staging / "cellular"
        cellular_target.mkdir(mode=0o755)
        cellular_target.chmod(0o755)
        for path in (firmware, metadata):
            destination = cellular_target / path.name
            shutil.copy2(path, destination)
            destination.chmod(0o644)
        cellular_version = cellular["version"]

    # Optional repair declaration: sources are relative to the package's app/ tree.
    # The installer, not the archive, selects the inactive /app/releases/vN root.
    system_install_path = root / "system_install.json"
    system_install_included = system_install_path.exists() or system_install_path.is_symlink()
    if system_install_included:
        if system_install_path.is_symlink() or not system_install_path.is_file():
            raise SystemExit("system_install.json 必须是普通文件")
        if system_install_path.stat().st_size > 64 * 1024:
            raise SystemExit("system_install.json 超过 64 KiB 限制")

        def unique_keys(pairs):
            result = {}
            for key, value in pairs:
                if key in result:
                    raise ValueError("system_install.json 包含重复键: " + key)
                result[key] = value
            return result

        try:
            declaration = json.loads(
                system_install_path.read_text(encoding="utf-8"),
                object_pairs_hook=unique_keys,
            )
        except (UnicodeError, json.JSONDecodeError, ValueError) as exc:
            raise SystemExit("system_install.json 格式错误: " + str(exc)) from exc
        if (not isinstance(declaration, dict)
                or set(declaration) != {"schema_version", "files"}
                or type(declaration["schema_version"]) is not int
                or declaration["schema_version"] != 1
                or not isinstance(declaration["files"], list)
                or not 1 <= len(declaration["files"]) <= 64):
            raise SystemExit("system_install.json 必须包含 schema_version=1 和非空 files 数组")

        def valid_components(value, absolute):
            if not isinstance(value, str) or not value or "\x00" in value:
                return False
            if any(ord(char) < 32 or ord(char) == 127 for char in value):
                return False
            if value.startswith("/") != absolute:
                return False
            components = value.split("/")[1:] if absolute else value.split("/")
            return bool(components) and all(component not in ("", ".", "..") for component in components)

        targets = set()
        for index, item in enumerate(declaration["files"]):
            if not isinstance(item, dict) or set(item) != {"source", "destination"}:
                raise SystemExit(f"system_install.json files[{index}] 必须只包含 source 和 destination")
            source = item["source"]
            destination = item["destination"]
            if not valid_components(source, False):
                raise SystemExit(f"system_install.json files[{index}].source 必须是相对 app/ 的安全路径")
            if not valid_components(destination, True):
                raise SystemExit(f"system_install.json files[{index}].destination 必须是安全绝对路径")
            if (destination != "/usr/sbin/linkg-supervisor"
                    and not destination.startswith(("/vendor/firmware/", "/lib/firmware/"))):
                raise SystemExit("system_install.json 不允许覆盖该系统路径: " + destination)
            if destination in targets:
                raise SystemExit("system_install.json 重复目标路径: " + destination)
            targets.add(destination)
            source_file = staging / source if source.startswith("app/") else staging / "app" / source
            if source_file.is_symlink() or not source_file.is_file():
                raise SystemExit("system_install.json 指定的源文件不存在或不是普通文件: " + source)
            if destination == "/usr/sbin/linkg-supervisor" and not os.access(source_file, os.X_OK):
                raise SystemExit("system_install.json 中 Supervisor 源文件没有执行权限: " + source)
        shutil.copy2(system_install_path, staging / "system_install.json")

    for relative in required:
        path = staging / relative
        if path.is_symlink() or not path.is_file():
            raise SystemExit("缺少必需普通文件: " + relative)
    if (staging / "app" / "bin" / "qdloader").stat().st_size == 0:
        raise SystemExit("app/bin/qdloader 不能为空文件")
    for relative in executables:
        if not os.access(staging / relative, os.X_OK):
            raise SystemExit("必需程序没有执行权限: " + relative)

    # Keep the manually maintained www/version.json unchanged in the upgrade package.

    entries = check_tree(staging)
    manifest_lines = []
    total_bytes = 0
    for path in entries:
        relative = path.relative_to(staging).as_posix()
        if path.is_symlink():
            target = os.readlink(path)
            data = target.encode("utf-8")
            manifest_lines.append("L\t{}\t{}\t{}\t{}".format(
                len(data), hashlib.sha256(data).hexdigest(), relative, target))
        elif path.is_file():
            info = path.stat()
            size = info.st_size
            mode = stat.S_IMODE(info.st_mode)
            total_bytes += size
            manifest_lines.append("F\t{}\t{}\t{:04o}\t{}".format(
                size, hash_file(path), mode, relative))
    if total_bytes > 128 * 1024 * 1024:
        raise SystemExit("安装文件总大小超过 128 MiB 限制")

    manifest = staging / "FILES.txt"
    manifest.write_text("\n".join(manifest_lines) + "\n", encoding="utf-8")

    outdir.mkdir(parents=True, exist_ok=True)
    temporary_archive = Path(temp_dir) / "archive.tar.gz"
    encrypted_archive = None
    try:
        with temporary_archive.open("wb") as raw, gzip.GzipFile(fileobj=raw, mode="wb", mtime=0, filename="") as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.PAX_FORMAT) as tar:
                # Every member belongs to the single archive root: upgrade/.
                top = tarfile.TarInfo("upgrade/")
                top.type = tarfile.DIRTYPE
                top.mode = 0o755
                top.uid = top.gid = 0
                top.uname = top.gname = ""
                top.mtime = 0
                tar.addfile(top)
                for path in walk(staging):
                    info = tar.gettarinfo(str(path), arcname="upgrade/" + path.relative_to(staging).as_posix())
                    info.uid = info.gid = 0
                    info.uname = info.gname = ""
                    info.mtime = 0
                    if info.isreg():
                        with path.open("rb") as contents:
                            tar.addfile(info, contents)
                    else:
                        tar.addfile(info)
                # FILES.txt is already part of walk(staging); do not add it twice.
        with tempfile.NamedTemporaryFile(mode="wb", dir=outdir,
                                         prefix=".linkg-encrypted-", delete=False) as encrypted:
            encrypted_archive = Path(encrypted.name)
            encrypt_archive(temporary_archive, encrypted)
        if encrypted_archive.stat().st_size > UPLOAD_MAX_SIZE:
            raise ValueError("加密升级包超过现有 CGI 64 MiB 上限")
        os.replace(encrypted_archive, archive_path)
    finally:
        temporary_archive.unlink(missing_ok=True)
        if encrypted_archive is not None:
            encrypted_archive.unlink(missing_ok=True)

    def human_size(size):
        if size >= 1024 * 1024:
            return f"{size / (1024 * 1024):.2f} MiB"
        if size >= 1024:
            return f"{size / 1024:.2f} KiB"
        return f"{size} B"

    print("软件版本:", package_version)
    print("升级包生成成功:", archive_path)
    print("普通文件/符号链接记录:", len(manifest_lines))
    print("未压缩文件总大小:", human_size(total_bytes))
    print("加密升级包大小:", human_size(archive_path.stat().st_size))
    print("加密算法: AES-256-GCM")
    print("加密格式版本:", UPGRADE_FORMAT_VERSION)
    print("内部压缩包顶层目录: upgrade/")
    print("Kernel:", "included" if kernel_image.exists() else "not included (app-only)")
    print("Cellular:", "included (" + cellular_version + ")" if cellular_version else "not included")
    print("系统文件替换声明:", "included" if system_install_included else "not included")
    print("提示: 安装后端须先认证解密，再严格验证 FILES.txt 每一行及归档文件全集")
PY
