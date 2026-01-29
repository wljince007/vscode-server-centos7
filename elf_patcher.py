#!/usr/bin/env python3
"""
Tool to list or patch ELF interpreters recursively using patchelf.
这是使用trae的使用Gemino-3-Pro-Preview生成的，还是很强的人工智能。要求系统中已安装patchelf命令。

Usage:
	apt/yum install patchelf
    python3 -m elf_patch list .
    python3 -m elf_patch patch . $(pwd)/gnu/ld-linux-x86-64.so.2
"""

import os
import sys
import subprocess
import argparse
from pathlib import Path

def is_elf(filepath):
    """检查文件是否为ELF文件"""
    try:
        if os.path.islink(filepath) or not os.path.isfile(filepath):
            return False
        # 读取文件前4个字节判断Magic Number
        with open(filepath, 'rb') as f:
            header = f.read(4)
            return header == b'\x7fELF'
    except Exception:
        return False

def get_interpreter(filepath):
    """获取ELF文件的解释器路径"""
    try:
        # 调用 patchelf --print-interpreter
        result = subprocess.check_output(['patchelf', '--print-interpreter', filepath], stderr=subprocess.DEVNULL)
        return result.decode('utf-8').strip()
    except subprocess.CalledProcessError:
        # 可能不是动态链接的ELF文件，或者patchelf失败
        return None
    except FileNotFoundError:
        print("Error: 'patchelf' command not found. Please install patchelf.")
        sys.exit(1)
    except Exception as e:
        print(f"Error reading interpreter for {filepath}: {e}")
        return None

def set_interpreter(filepath, new_interpreter):
    """设置ELF文件的解释器路径"""
    try:
        subprocess.check_call(['patchelf', '--set-interpreter', new_interpreter, filepath], stderr=subprocess.DEVNULL)
        return True
    except subprocess.CalledProcessError:
        return False
    except FileNotFoundError:
        print("Error: 'patchelf' command not found. Please install patchelf.")
        sys.exit(1)
    except Exception as e:
        print(f"Error patching {filepath}: {e}")
        return False

def list_interpreters(directory):
    """递归列出目录下所有ELF文件的解释器"""
    if not os.path.exists(directory):
        print(f"Error: Directory '{directory}' does not exist.")
        return

    print(f"Scanning '{directory}' for ELF files...")
    found_any = False
    for root, dirs, files in os.walk(directory):
        for file in files:
            filepath = os.path.join(root, file)
            if is_elf(filepath):
                interpreter = get_interpreter(filepath)
                if interpreter:
                    print(f"[ELF] {filepath}")
                    print(f"      Interpreter: {interpreter}")
                    found_any = True
                else:
                    # 静态链接或其他情况
                    # print(f"[ELF] {filepath} (No interpreter found or static linked)")
                    pass
    
    if not found_any:
        print("No dynamic ELF files found.")

def patch_interpreters(directory, new_interpreter):
    """递归修改目录下所有ELF文件的解释器"""
    if not os.path.exists(directory):
        print(f"Error: Directory '{directory}' does not exist.")
        return

    print(f"Patching ELF files in '{directory}' with interpreter '{new_interpreter}'...")
    count = 0
    patched_count = 0
    
    # 排除 new_interpreter 所在目录及其所有父目录，避免改到自身/gnu 目录下的解释器
    exclude_dir = str(Path(new_interpreter).resolve().parent)
    
    for root, dirs, files in os.walk(directory):

        root_real = str(Path(root).resolve())
        if root_real == exclude_dir or root_real.startswith(exclude_dir + os.sep):
            dirs[:] = []
            continue
        
        for file in files:
            filepath = os.path.join(root, file)
            if is_elf(filepath):
                count += 1
                current_interpreter = get_interpreter(filepath)
                
                # 只有当存在解释器且与新解释器不同时才修改
                if current_interpreter:
                    if current_interpreter != new_interpreter:
                        print(f"Patching {filepath}...")
                        print(f"  Old: {current_interpreter}")
                        if set_interpreter(filepath, new_interpreter):
                            print(f"  New: {new_interpreter} [OK]")
                            patched_count += 1
                        else:
                            print(f"  Failed to patch.")
                    else:
                        print(f"Skipping {filepath} (Interpreter already matches)")
                else:
                    # print(f"Skipping {filepath} (No interpreter found)")
                    pass

    print(f"\nSummary: Found {count} ELF files. Patched {patched_count} files.")

def main():
    parser = argparse.ArgumentParser(description="Tool to list or patch ELF interpreters recursively using patchelf.")
    subparsers = parser.add_subparsers(dest='command', help='Available commands')

    # 子命令: list
    list_parser = subparsers.add_parser('list', help='Recursively list interpreters of ELF files. python3 -m elf_patch list .')
    list_parser.add_argument('directory', help='Directory to scan')

    # 子命令: patch
    patch_parser = subparsers.add_parser('patch', help='Recursively patch interpreters of ELF files\n\tpython3 -m elf_patch patch .  $(pwd)/gnu/ld-linux-x86-64.so.2')
    patch_parser.add_argument('directory', help='Directory to scan')
    patch_parser.add_argument('interpreter', help='New interpreter path (e.g., /lib64/ld-linux-x86-64.so.2)')

    args = parser.parse_args()

    if args.command == 'list':
        list_interpreters(args.directory)
    elif args.command == 'patch':
        patch_interpreters(args.directory, args.interpreter)

if __name__ == "__main__":
    main()
