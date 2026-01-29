#!/usr/bin/env python3
"""
这是使用Cursor的auto模型生成的修改elf的工具，提交了几次会话，大致用了5$
ELF 修补核心逻辑（使用 pyelftools 库）

提供能力：
- 判断是否 ELF
- 读取 PT_INTERP（解释器路径）
- 写入新的解释器路径（支持更长路径：将字符串追加到文件末尾，并更新 PT_INTERP Program Header）
- 对单个文件执行"临时文件写入 -> 原文件备份 -> 原子替换"的修补流程

说明：
- 使用 `pyelftools` 进行 ELF 解析和读取
- 写入操作仍需要直接操作二进制（pyelftools 不提供写入 API）
"""

import struct
from pathlib import Path
from typing import Optional, Tuple, Iterable
import os
import sys
import argparse

try:
    from elftools.elf.elffile import ELFFile
    from elftools.elf.segments import Segment
except ImportError:
    raise ImportError("需要安装 pyelftools: pip install pyelftools")


class ELFPatchError(Exception):
    """ELF 修补相关错误"""
    pass


def is_elf_file(path: str) -> bool:
    """检查文件是否为 ELF 格式"""
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def get_interpreter(path: str) -> Optional[str]:
    """
    获取 ELF 的解释器路径（PT_INTERP），静态链接/无 PT_INTERP 时返回 None。
    使用 pyelftools 库实现。
    """
    try:
        with open(path, "rb") as f:
            elf = ELFFile(f)
            
            # 遍历所有段，查找 PT_INTERP
            for segment in elf.iter_segments():
                if segment.header.p_type == 'PT_INTERP':
                    # 读取解释器字符串
                    interp_data = segment.data()
                    if interp_data:
                        interp_str = interp_data.rstrip(b'\x00').decode('utf-8', errors='strict')
                        return interp_str
            return None
    except ELFPatchError:
        raise
    except Exception as e:
        raise ELFPatchError(f"读取ELF解释器失败 {path}: {e}") from e

def set_interpreter(input_path: str, output_path: str, new_interpreter: str) -> None:
    """
    将 input_path 的 PT_INTERP 覆盖为 new_interpreter，并写入到 output_path。

    使用 patchelf 命令行工具（开源库）实现，避免自己实现二进制写入逻辑。
    如果 patchelf 不可用，会抛出异常。
    """
    import subprocess
    import shutil
    
    # 查找 patchelf 命令
    patchelf_cmd = None
    for cmd in ['./patchelf', '/usr/bin/patchelf', '/usr/local/bin/patchelf']:
        if shutil.which(cmd):
            patchelf_cmd = cmd
            print(f"patchelf_cmd:{patchelf_cmd}")
            break
    
    if not patchelf_cmd:
        raise ELFPatchError(
            f"未找到 patchelf 命令。请安装 patchelf: "
            f"yum install patchelf 或从 https://github.com/NixOS/patchelf 编译安装"
        )
    
    try:
        # 如果输出路径和输入路径相同，先复制到临时文件
        if input_path == output_path:
            import tempfile
            tmp_file = tempfile.NamedTemporaryFile(delete=False, dir=os.path.dirname(output_path))
            tmp_path = tmp_file.name
            tmp_file.close()
            shutil.copy2(input_path, tmp_path)
            input_for_patchelf = tmp_path
        else:
            # 先复制输入文件到输出路径
            shutil.copy2(input_path, output_path)
            input_for_patchelf = output_path
            tmp_path = None
        
        # 使用 patchelf 设置解释器
        # patchelf --set-interpreter <new_interpreter> <file>
        result = subprocess.run(
            [patchelf_cmd, '--set-interpreter', new_interpreter, input_for_patchelf]
        )
        
        if result.returncode != 0:
            error_msg = result.stderr.strip() if result.stderr else result.stdout.strip()
            if tmp_path and os.path.exists(tmp_path):
                os.unlink(tmp_path)
            raise ELFPatchError(f"patchelf 执行失败: {error_msg}")
        
        # 如果使用了临时文件，移动到最终位置
        if tmp_path:
            if os.path.exists(output_path):
                os.unlink(output_path)
            os.rename(tmp_path, output_path)
            
    except subprocess.CalledProcessError as e:
        raise ELFPatchError(f"patchelf 执行失败: {e}") from e
    except FileNotFoundError:
        raise ELFPatchError(f"未找到 patchelf 命令: {patchelf_cmd}")
    except Exception as e:
        raise ELFPatchError(f"设置ELF解释器失败 {input_path}: {e}") from e


def patch_file(
    filepath: str,
    old_interpreter: str,
    new_interpreter: str,
    *,
    backup_ext: str = ".patchbak",
    tmp_ext: str = ".patchtmp",
    create_backup: bool = True,
) -> Tuple[bool, bool, Optional[str]]:
    """
    修补单个 ELF 文件（对齐 code.c 的行为）。

    参数:
    - create_backup: 是否创建备份文件（默认 True）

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
        tmp_path = Path(d / f".{p.name}{tmp_ext}")
        bak_path = Path(d / f".{p.name}{backup_ext}") if create_backup else None

        # 若存在备份，先恢复（可能上次失败）
        if create_backup and bak_path and bak_path.exists():
            bak_path.replace(p)
        
        # 使用 pyelftools 读取当前解释器
        current = get_interpreter(str(p))
        if current is None:
            return (False, True, None)

        if current != old_interpreter:
            return (False, True, None)

        # 先保存原文件的权限（在替换之前）
        original_mode = p.stat().st_mode
        
        # 写临时文件
        set_interpreter(str(p), str(tmp_path), new_interpreter)

        # 保留原有权限（包括可执行位）
        try:
            os.chmod(str(tmp_path), original_mode)
        except OSError:
            # 权限复制失败不视为致命错误，继续后续替换流程
            pass

        # 根据是否创建备份来决定替换方式
        if create_backup and bak_path:
            # 原文件 -> 备份，临时 -> 原文件（尽量原子）
            p.replace(bak_path)
            tmp_path.replace(p)
        else:
            # 不创建备份，直接替换：临时文件 -> 原文件位置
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


def patch_dir_interpreters(root_dir: str, old_interpreter: str, new_interpreter: str, create_backup: bool = True) -> None:
    """
    功能 2：递归一个目录下所有 ELF 文件，修改其解释器路径：
    仅当当前解释器 == old_interpreter 时才会修改。
    
    参数:
    - create_backup: 是否创建备份文件（默认 True）
    """
    total = 0
    patched = 0
    skipped = 0
    failed = 0

    # 排除 new_interpreter 所在目录及其所有父目录，避免改到自身/gnu 目录下的解释器
    exclude = [Path(new_interpreter).resolve().parent]

    for p in iter_elf_files(root_dir, exclude_under=exclude):
        total += 1
        ok, sk, err = patch_file(str(p), old_interpreter, new_interpreter, create_backup=create_backup)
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
    p_patch.add_argument(
        "--backup",
        action="store_true",
        help="不创建备份文件（默认会创建 .patchbak 备份文件）",
    )

    args = parser.parse_args(argv)


    if args.cmd == "list":
        print(f"args.dir:{args.dir}, args.new_interpreter:{args.new_interpreter}")
        list_interpreters(args.dir, args.new_interpreter)
        return 0
    elif args.cmd == "patch":
        create_backup = args.backup
        print(f"args.dir:{args.dir}, args.old:{args.old}, args.new:{args.new}, create_backup:{create_backup}")
        patch_dir_interpreters(args.dir, args.old, args.new, create_backup=create_backup)
        return 0

    parser.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(_main_cli())
