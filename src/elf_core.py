#!/usr/bin/env python3
"""
ELF 修补核心逻辑（纯 Python）

提供能力：
- 判断是否 ELF
- 读取 PT_INTERP（解释器路径）
- 写入新的解释器路径（支持更长路径：将字符串追加到文件末尾，并更新 PT_INTERP Program Header）
- 对单个文件执行“临时文件写入 -> 原文件备份 -> 原子替换”的修补流程

说明：
- `pyelftools` 主要用于解析，不包含稳定的“写回”API；这里直接按 ELF 规范修改二进制。
"""

import struct
from pathlib import Path
from typing import Optional, Tuple, Iterable
import os
import sys
import argparse


class ELFPatchError(Exception):
    """ELF 修补相关错误"""


def is_elf_file(path: str) -> bool:
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def _elf_endian_and_class(data: bytes) -> Tuple[str, int]:
    if len(data) < 16 or data[0:4] != b"\x7fELF":
        raise ELFPatchError("不是ELF文件")

    ei_class = data[4]  # 1=32, 2=64
    ei_data = data[5]   # 1=little, 2=big

    if ei_class not in (1, 2):
        raise ELFPatchError(f"未知ELF类: {ei_class}")
    if ei_data == 1:
        endian = "<"
    elif ei_data == 2:
        endian = ">"
    else:
        raise ELFPatchError(f"未知ELF字节序: {ei_data}")
    return endian, ei_class


def _read_ehdr_phinfo(data: bytes) -> Tuple[int, int, int, int]:
    """
    返回 (phoff, phentsize, phnum, ei_class)
    """
    endian, ei_class = _elf_endian_and_class(data)

    if ei_class == 1:
        # Elf32_Ehdr
        # e_phoff at 28 (uint32), e_ehsize at 40, e_phentsize at 42, e_phnum at 44
        e_phoff = struct.unpack_from(endian + "I", data, 28)[0]
        e_phentsize = struct.unpack_from(endian + "H", data, 42)[0]
        e_phnum = struct.unpack_from(endian + "H", data, 44)[0]
        e_ehsize = struct.unpack_from(endian + "H", data, 40)[0]
    else:
        # Elf64_Ehdr
        # e_phoff at 32 (uint64), e_ehsize at 52, e_phentsize at 54, e_phnum at 56
        e_phoff = struct.unpack_from(endian + "Q", data, 32)[0]
        e_phentsize = struct.unpack_from(endian + "H", data, 54)[0]
        e_phnum = struct.unpack_from(endian + "H", data, 56)[0]
        e_ehsize = struct.unpack_from(endian + "H", data, 52)[0]

    if e_phoff == 0 or e_phnum == 0:
        raise ELFPatchError("ELF没有Program Header Table")

    if e_phentsize == 0:
        raise ELFPatchError("ELF Program Header entry size 为 0")

    if len(data) < e_ehsize:
        raise ELFPatchError("ELF header 不完整")

    return int(e_phoff), int(e_phentsize), int(e_phnum), int(ei_class)


def _iter_phdrs(data: bytes):
    """
    迭代 program headers，yield (index, p_type, fields_dict, endian, ei_class, entry_offset)
    """
    endian, ei_class = _elf_endian_and_class(data)
    phoff, phentsize, phnum, _ = _read_ehdr_phinfo(data)

    for i in range(phnum):
        off = phoff + i * phentsize
        if off + phentsize > len(data):
            raise ELFPatchError("Program Header Table 超出文件范围")

        if ei_class == 1:
            # Elf32_Phdr: 8 * uint32
            (p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align) = struct.unpack_from(
                endian + "IIIIIIII", data, off
            )
            yield i, int(p_type), {
                "p_offset": int(p_offset),
                "p_filesz": int(p_filesz),
                "p_memsz": int(p_memsz),
                "p_flags": int(p_flags),
                "p_align": int(p_align),
            }, endian, ei_class, off
        else:
            # Elf64_Phdr: p_type(u32), p_flags(u32), then 6 * u64
            (p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align) = struct.unpack_from(
                endian + "IIQQQQQQ", data, off
            )
            yield i, int(p_type), {
                "p_offset": int(p_offset),
                "p_filesz": int(p_filesz),
                "p_memsz": int(p_memsz),
                "p_flags": int(p_flags),
                "p_align": int(p_align),
            }, endian, ei_class, off


def _write_phdr_interp(data: bytearray, entry_offset: int, endian: str, ei_class: int, new_offset: int, new_size: int) -> None:
    """
    覆写 PT_INTERP 对应 program header 的 offset/filesz/memsz。
    其余字段保持不变。
    """
    if ei_class == 1:
        # 读出原 entry，改三项后写回
        (p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align) = struct.unpack_from(
            endian + "IIIIIIII", data, entry_offset
        )
        packed = struct.pack(
            endian + "IIIIIIII",
            int(p_type),
            int(new_offset),
            int(p_vaddr),
            int(p_paddr),
            int(new_size),
            int(new_size),
            int(p_flags),
            int(p_align),
        )
        data[entry_offset:entry_offset + len(packed)] = packed
    else:
        (p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align) = struct.unpack_from(
            endian + "IIQQQQQQ", data, entry_offset
        )
        packed = struct.pack(
            endian + "IIQQQQQQ",
            int(p_type),
            int(p_flags),
            int(new_offset),
            int(p_vaddr),
            int(p_paddr),
            int(new_size),
            int(new_size),
            int(p_align),
        )
        data[entry_offset:entry_offset + len(packed)] = packed


def get_interpreter(path: str) -> Optional[str]:
    """
    获取 ELF 的解释器路径（PT_INTERP），静态链接/无 PT_INTERP 时返回 None。
    """
    try:
        with open(path, "rb") as f:
            data = f.read()

        for _, p_type, fields, _, _, _ in _iter_phdrs(data):
            # PT_INTERP = 3
            if p_type != 3:
                continue
            off = fields["p_offset"]
            siz = fields["p_filesz"]
            if off + siz > len(data):
                raise ELFPatchError("PT_INTERP 超出文件范围")
            raw = data[off:off + siz]
            return raw.split(b"\x00", 1)[0].decode("utf-8", errors="strict")
        return None
    except ELFPatchError:
        raise
    except Exception as e:
        raise ELFPatchError(f"读取ELF解释器失败 {path}: {e}") from e


def set_interpreter(input_path: str, output_path: str, new_interpreter: str) -> None:
    """
    将 input_path 的 PT_INTERP 覆盖为 new_interpreter，并写入到 output_path。

    通过“追加字符串到文件末尾 + 更新 PT_INTERP program header”实现，
    支持 new_interpreter 变长（比旧值更长也可以）。
    """
    try:
        with open(input_path, "rb") as f:
            data = bytearray(f.read())

        interp_entry = None
        for _, p_type, fields, endian, ei_class, entry_off in _iter_phdrs(bytes(data)):
            if p_type == 3:  # PT_INTERP
                interp_entry = (endian, ei_class, entry_off, fields)
                break

        if interp_entry is None:
            raise ELFPatchError(f"文件没有PT_INTERP段（可能是静态链接）: {input_path}")

        new_blob = new_interpreter.encode("utf-8") + b"\x00"
        new_offset = len(data)
        data.extend(new_blob)

        endian, ei_class, entry_off, _fields = interp_entry
        _write_phdr_interp(data, entry_off, endian, ei_class, new_offset, len(new_blob))

        with open(output_path, "wb") as out:
            out.write(data)
    except ELFPatchError:
        raise
    except Exception as e:
        raise ELFPatchError(f"设置ELF解释器失败 {input_path}: {e}") from e


def patch_file(
    filepath: str,
    old_interpreter: str,
    new_interpreter: str,
    *,
    backup_ext: str = ".patchbak",
    tmp_ext: str = ".patchtmp",
) -> Tuple[bool, bool, Optional[str]]:
    """
    修补单个 ELF 文件（对齐 code.c 的行为）。

    返回值：(success, skipped, error)
    - success: 成功修补
    - skipped: 跳过（非 ELF、无 PT_INTERP、解释器不匹配、备份/临时文件等）
    - error: 失败原因（仅在非 skipped 的失败场景）
    """
    p = Path(filepath)

    # 跳过备份/临时文件
    if str(p).endswith(backup_ext) or str(p).endswith(tmp_ext):
        return (False, True, None)

    try:
        if not p.is_file():
            return (False, True, None)

        if p.stat().st_size <= 4:
            return (False, True, None)

        if not is_elf_file(str(p)):
            return (False, True, None)

        d = p.parent
        tmp_path = d / f".{p.name}{tmp_ext}"
        bak_path = d / f".{p.name}{backup_ext}"

        # 若存在备份，先恢复（可能上次失败）
        if bak_path.exists():
            bak_path.replace(p)

        current = get_interpreter(str(p))
        if current is None:
            return (False, True, None)

        if current != old_interpreter:
            return (False, True, None)

        # 写临时文件
        set_interpreter(str(p), str(tmp_path), new_interpreter)

        # 保留原有权限（包括可执行位）
        try:
            os.chmod(str(tmp_path), p.stat().st_mode)
        except OSError:
            # 权限复制失败不视为致命错误，继续后续替换流程
            pass

        # 原文件 -> 备份，临时 -> 原文件（尽量原子）
        p.replace(bak_path)
        tmp_path.replace(p)

        return (True, False, None)
    except ELFPatchError as e:
        try:
            if "tmp_path" in locals() and tmp_path.exists():
                tmp_path.unlink()
        except Exception:
            pass
        return (False, False, str(e))
    except Exception as e:
        try:
            if "tmp_path" in locals() and tmp_path.exists():
                tmp_path.unlink()
        except Exception:
            pass
        return (False, False, f"修补失败: {e}")


def iter_elf_files(root_dir: str, exclude_under: Optional[Iterable[Path]] = None):
    """
    递归遍历 root_dir 下的所有普通文件，过滤出 ELF 文件。
    如果提供 exclude_under，则会排除这些目录及其所有子目录。
    典型用法：exclude_under = [Path(new_interpreter).resolve().parent]
    """
    root_path = Path(root_dir)
    exclude_roots = []
    if exclude_under:
        for p in exclude_under:
            try:
                exclude_roots.append(Path(p).resolve())
            except Exception:
                continue

    for dirpath, dirnames, filenames in os.walk(root_path, followlinks=False):
        cur_dir = Path(dirpath).resolve()
        # 如果当前目录在任一排除根目录之下，则跳过整个子树
        if any(cur_dir == ex or ex in cur_dir.parents for ex in exclude_roots):
            dirnames[:] = []
            continue

        # 跳过以 . 开头的隐藏目录，和类似 .git/.cache 这类
        dirnames[:] = [d for d in dirnames if not d.startswith(".")]
        for name in filenames:
            p = Path(dirpath) / name
            try:
                if p.is_file() and is_elf_file(str(p)):
                    yield p
            except OSError:
                continue


def list_interpreters(root_dir: str, new_interpreter: Optional[str] = None) -> None:
    """
    功能 1：递归一个目录下所有 ELF 文件，显示其解释器路径。
    如果提供 new_interpreter，则会自动排除 new_interpreter 所在目录及其所有父目录，
    以避免扫描/展示新解释器目录本身。
    """
    exclude = None
    if new_interpreter:
        try:
            exclude = [Path(new_interpreter).resolve().parent]
        except Exception:
            exclude = None

    for p in iter_elf_files(root_dir, exclude_under=exclude):
        try:
            interp = get_interpreter(str(p))
        except ELFPatchError as e:
            print(f"{p}: ERROR: {e}")
            continue
        if interp is None:
            print(f"{p}: <no PT_INTERP>")
        else:
            print(f"{p}: {interp}")


def patch_dir_interpreters(root_dir: str, old_interpreter: str, new_interpreter: str) -> None:
    """
    功能 2：递归一个目录下所有 ELF 文件，修改其解释器路径：
    仅当当前解释器 == old_interpreter 时才会修改。
    """
    total = 0
    patched = 0
    skipped = 0
    failed = 0

    # 排除 new_interpreter 所在目录及其所有父目录，避免改到自身/gnu 目录下的解释器
    exclude = [Path(new_interpreter).resolve().parent]

    for p in iter_elf_files(root_dir, exclude_under=exclude):
        total += 1
        ok, sk, err = patch_file(str(p), old_interpreter, new_interpreter)
        if ok:
            patched += 1
            print(f"PATCHED: {p}")
        elif sk:
            skipped += 1
        else:
            failed += 1
            print(f"FAILED: {p}: {err}")

    print(f"总计 ELF: {total}, 已修改: {patched}, 跳过: {skipped}, 失败: {failed}")


def _main_cli(argv=None) -> int:
    """
    简单命令行入口：

    1) 列出解释器：
       python3 -m elf_core list DIR

    2) 递归修改解释器：
       python3 -m elf_core patch DIR OLD_INTERP NEW_INTERP
    """
    parser = argparse.ArgumentParser(description="ELF 解释器路径工具")
    sub = parser.add_subparsers(dest="cmd")

    p_list = sub.add_parser("list", help="递归列出目录下所有 ELF 的解释器路径")
    p_list.add_argument("dir", help="要遍历的目录")
    p_list.add_argument(
        "--new-interp",
        dest="new_interpreter",
        help="（可选）新的解释器路径，用于自动排除其所在目录及所有父目录",
    )

    p_patch = sub.add_parser("patch", help="递归修改目录下 ELF 的解释器路径")
    p_patch.add_argument("dir", help="要遍历的目录")
    p_patch.add_argument("old", help="旧的解释器路径（仅匹配此路径的 ELF 会被修改）")
    p_patch.add_argument("new", help="新的解释器路径")

    args = parser.parse_args(argv)

    if args.cmd == "list":
        list_interpreters(args.dir, args.new_interpreter)
        return 0
    elif args.cmd == "patch":
        patch_dir_interpreters(args.dir, args.old, args.new)
        return 0

    parser.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(_main_cli())

