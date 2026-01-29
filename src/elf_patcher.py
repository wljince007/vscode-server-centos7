#!/usr/bin/env python3
"""
VS Code Server 二进制文件修补工具（Python版本，方案二）

目标：功能对齐 `src/code.c`：
- 解析自身路径中的 commit_id，定位 server/ extensions / real cli / patch.log / gnu 解释器路径
- 修补：CLI、server 目录、extensions.json 中记录的扩展目录
- 创建 /tmp/vscode-skip-server-requirements-check
- `--patch-now`：修补后执行 `<realcli> --version` 并返回状态
- 默认模式：修补后 fork/exec 等价行为
  - C 版本：父进程 execv(realcli, argv)；子进程监控 extensions.json 的写入关闭事件
  - Python 版本：主进程启动 watchdog 监控线程后，直接 exec 到 real cli（进程替换）
"""

import json
import logging
import os
import platform
import subprocess
import sys
import time
from pathlib import Path

from watchdog.events import FileSystemEventHandler
from watchdog.observers import Observer

# 让“同目录下的 elf_core.py”可直接被 import（便于把本脚本重命名为 code-<commit> 后一起分发）
_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

from elf_core import (  # noqa: E402
    patch_file,
    list_interpreters,
    patch_dir_interpreters,
)

# 备份文件扩展名
BAKEXT = '.patchbak'
# 临时文件扩展名
TMPEXT = '.patchtmp'
# 已修补标记文件扩展名
PATCHEDEXT = '.patched'

# 根据 CPU 架构定义库目录和解释器名称
ARCH = platform.machine()
if ARCH == 'x86_64':
    LIBDIR = '/lib64'
    INTERP = 'ld-linux-x86-64.so.2'
elif ARCH == 'i386':
    LIBDIR = '/lib'
    INTERP = 'ld-linux.so.2'
elif ARCH in ('arm', 'armv7l'):
    LIBDIR = '/lib'
    INTERP = 'ld-linux-armhf.so.3'
elif ARCH == 'aarch64':
    LIBDIR = '/lib'
    INTERP = 'ld-linux-aarch64.so.1'
else:
    raise RuntimeError(f"Unsupported CPU architecture: {ARCH}")

# 全局变量
opt_patch_now = False
glibc_interp = f"{LIBDIR}/{INTERP}"
glibc_interp_new = None
serverdir_path = None
extdir_path = None
extjson_path = None
realcli_path = None
patchlog_path = None

# 配置日志
logger = None


def setup_logging(log_path):
    """设置日志"""
    global logger
    logger = logging.getLogger('vscode-patch')
    logger.setLevel(logging.INFO)
    
    # 文件处理器
    file_handler = logging.FileHandler(log_path, mode='a')
    file_handler.setLevel(logging.INFO)
    
    # 控制台处理器
    console_handler = logging.StreamHandler()
    console_handler.setLevel(logging.INFO)
    
    # 格式化器
    formatter = logging.Formatter(
        '%(asctime)s [%(filename)s:%(funcName)s():%(lineno)d] %(message)s',
        datefmt='%a %b %d %H:%M:%S %Y'
    )
    file_handler.setFormatter(formatter)
    console_handler.setFormatter(formatter)
    
    logger.addHandler(file_handler)
    logger.addHandler(console_handler)
    
    return logger


def log_error(message, exc_info=False):
    """记录错误日志"""
    if logger:
        logger.error(message, exc_info=exc_info)
    else:
        print(f"ERROR: {message}", file=sys.stderr)


def log_info(message):
    """记录信息日志"""
    if logger:
        logger.info(message)
    else:
        print(f"INFO: {message}")


def setup_paths() -> None:
    """初始化所有路径变量"""
    global glibc_interp_new, serverdir_path, extdir_path
    global extjson_path, realcli_path, patchlog_path
    
    # 获取当前可执行文件的真实路径
    # Python 脚本下 /proc/self/exe 指向 python 解释器，不是脚本本身；
    # 因此用 argv[0]（脚本路径）来对齐 C 版本"通过自身文件名读取 commit_id"。
    # 尝试多种方式获取脚本路径
    selfexe = None
    if os.path.exists(sys.argv[0]):
        selfexe = Path(sys.argv[0]).resolve()
    elif os.path.isabs(sys.argv[0]):
        selfexe = Path(sys.argv[0])
    else:
        # 尝试从当前工作目录查找
        cwd_exe = Path.cwd() / sys.argv[0]
        if cwd_exe.exists():
            selfexe = cwd_exe.resolve()
        else:
            # 尝试从脚本所在目录查找（如果通过模块导入）
            script_dir = Path(__file__).parent if '__file__' in globals() else Path.cwd()
            script_exe = script_dir / sys.argv[0]
            if script_exe.exists():
                selfexe = script_exe.resolve()
    
    if selfexe is None or not selfexe.exists():
        raise RuntimeError(f"无法获取脚本路径: {sys.argv[0]} (当前工作目录: {os.getcwd()})")
    
    # 从文件名中提取 commit ID（格式：code-<40位hex>）
    fname = selfexe.name
    if not fname.startswith("code-"):
        raise RuntimeError(f"未知的文件名格式: {fname}")
    
    commit_id = fname[5:45]  # 提取 40 位 hex
    if len(commit_id) != 40 or not all(c in "0123456789abcdef" for c in commit_id):
        raise RuntimeError(f"无法从文件名提取commit_id: {fname}")
    
    dname = selfexe.parent
    
    # 构建 VS Code Server 目录路径
    serverdir_path = dname / "cli" / "servers" / f"Stable-{commit_id}" / "server"
    
    # 构建扩展目录路径
    extdir_path = dname / "extensions"
    
    # 构建扩展列表 JSON 文件路径
    extjson_path = extdir_path / 'extensions.json'
    
    # 构建新的 glibc 解释器路径
    glibc_interp_new = str(dname / "gnu" / INTERP)
    
    # 构建真实的 CLI 可执行文件路径
    realcli_path = dname / f'{fname}-cli'
    
    # 构建修补日志文件路径
    patchlog_path = dname / "patch.log"


def check_patched(path):
    """检查路径是否已经被修补过"""
    if opt_patch_now:
        return False
    
    path = Path(path)
    patched_file = path.parent / f".{path.name}{PATCHEDEXT}"
    
    if not patched_file.exists():
        return False
    
    try:
        # 读取之前保存的路径
        with open(patched_file, 'r') as f:
            saved_path = f.read().strip()
        
        # 比较绝对路径
        abs_path = str(path.resolve())
        return abs_path == saved_path
    except Exception:
        return False


def set_patched(path):
    """设置路径为已修补状态"""
    path = Path(path)
    patched_file = path.parent / f".{path.name}{PATCHEDEXT}"
    
    try:
        abs_path = str(path.resolve())
        with open(patched_file, 'w') as f:
            f.write(abs_path)
        return True
    except Exception as e:
        log_error(f"设置已修补标记失败 {path}: {e}")
        return False


def patch_dir(dirpath, old_interp, new_interp):
    """修补目录中的所有 ELF 文件"""
    dirpath = Path(dirpath)
    
    # 检查是否已经修补过
    if check_patched(dirpath):
        return True
    
    if not dirpath.exists():
        log_error(f"目录不存在: {dirpath}")
        return False
    
    if not dirpath.is_dir():
        log_error(f"不是目录: {dirpath}")
        return False
    
    # 递归遍历目录
    patched_count = 0
    skipped_count = 0
    error_count = 0
    
    for root, dirs, files in os.walk(dirpath, followlinks=False):
        for file in files:
            filepath = Path(root) / file
            
            # 跳过备份和临时文件
            if filepath.suffix in (BAKEXT, TMPEXT):
                continue
            
            success, skipped, error = patch_file(
                str(filepath), old_interp, new_interp
            )
            
            if success:
                patched_count += 1
            elif skipped:
                skipped_count += 1
            else:
                error_count += 1
                if error:
                    log_error(f"修补文件失败 {filepath}: {error}")
    
    log_info(f"目录修补完成 {dirpath}: 成功={patched_count}, 跳过={skipped_count}, 错误={error_count}")
    
    # 标记目录为已修补
    set_patched(dirpath)
    
    return error_count == 0


def patch_cli(cli_path, old_interp, new_interp):
    """修补 CLI 可执行文件"""
    cli_path = Path(cli_path)
    
    # 检查是否已经修补过
    if check_patched(cli_path):
        return True
    
    if not cli_path.exists():
        log_error(f"CLI文件不存在: {cli_path}")
        return False
    
    success, skipped, error = patch_file(str(cli_path), old_interp, new_interp)
    
    if success:
        log_info(f"CLI文件修补成功: {cli_path}")
        set_patched(cli_path)
        return True
    elif skipped:
        log_info(f"CLI文件跳过修补: {cli_path}")
        return True
    else:
        if error:
            log_error(f"CLI文件修补失败 {cli_path}: {error}")
        return False


def patch_extensions(extjson_path, old_interp, new_interp):
    """修补所有扩展目录"""
    extjson_path = Path(extjson_path)
    extdir = extjson_path.parent
    
    # 确保扩展目录存在
    extdir.mkdir(parents=True, exist_ok=True)
    
    # 如果JSON文件不存在或为空，直接返回
    if not extjson_path.exists() or extjson_path.stat().st_size == 0:
        return True
    
    try:
        # 读取并解析JSON
        with open(extjson_path, 'r') as f:
            extensions = json.load(f)
        
        if not isinstance(extensions, list):
            log_error(f"扩展列表格式错误: {extjson_path}")
            return False
        
        # 遍历每个扩展
        for ext in extensions:
            try:
                location = ext.get('location', {})
                dirpath = location.get('path')
                
                if dirpath:
                    patch_dir(dirpath, old_interp, new_interp)
            except Exception as e:
                log_error(f"处理扩展失败: {e}", exc_info=True)
                continue
        
        return True
        
    except json.JSONDecodeError as e:
        log_error(f"解析扩展列表JSON失败 {extjson_path}: {e}")
        return False
    except Exception as e:
        log_error(f"读取扩展列表失败 {extjson_path}: {e}", exc_info=True)
        return False


def create_skip_check_file():
    """创建跳过服务器要求检查的标记文件"""
    skip_file = Path('/tmp/vscode-skip-server-requirements-check')
    try:
        skip_file.touch()
        return True
    except Exception as e:
        log_error(f"创建跳过检查文件失败: {e}")
        return False


class ExtensionsFileHandler(FileSystemEventHandler):
    """扩展列表文件监控处理器"""
    
    def __init__(self, extjson_path, old_interp, new_interp):
        self.extjson_path = Path(extjson_path)
        self.old_interp = old_interp
        self.new_interp = new_interp
        self.last_modified = 0
    
    def on_closed(self, event):
        """watchdog 关闭事件（并非所有后端都支持）"""
        if event.src_path == str(self.extjson_path):
            time.sleep(5)
            log_info(f"检测到扩展列表文件变化: {self.extjson_path}")
            patch_extensions(self.extjson_path, self.old_interp, self.new_interp)

    def on_modified(self, event):
        """
        更通用：多数平台/后端都会触发 modified。
        为对齐 C 版本 IN_CLOSE_WRITE，这里做简单节流，避免频繁触发。
        """
        if event.src_path != str(self.extjson_path):
            return
        now = time.time()
        if now - self.last_modified < 2:
            return
        self.last_modified = now
        time.sleep(5)
        log_info(f"检测到扩展列表文件变化: {self.extjson_path}")
        patch_extensions(self.extjson_path, self.old_interp, self.new_interp)


def start_monitor(extjson_path, old_interp, new_interp) -> Observer:
    """启动监控线程（返回 Observer 对象，调用方负责 stop/join）。"""
    extjson_path = Path(extjson_path)
    
    # 确保父目录存在
    extjson_path.parent.mkdir(parents=True, exist_ok=True)
    
    # 创建监控器
    event_handler = ExtensionsFileHandler(extjson_path, old_interp, new_interp)
    observer = Observer()
    observer.schedule(event_handler, str(extjson_path.parent), recursive=False)
    observer.start()
    log_info("开始监控扩展目录（后台线程）...")
    return observer


def monitor_loop(extjson_path, old_interp, new_interp, parent_pid: int) -> int:
    """
    子进程监控循环：父进程 exec 到真实 CLI 后，子进程继续监控。
    当父进程退出（ppid 变化）时退出。
    """
    observer = start_monitor(extjson_path, old_interp, new_interp)
    try:
        while True:
            if os.getppid() != parent_pid:
                return 0
            time.sleep(1)
    finally:
        observer.stop()
        observer.join()


def patch_now() -> bool:
    """立即修补模式"""
    log_info("进入立即修补模式")
    
    # 修补 CLI 可执行文件
    if not patch_cli(realcli_path, glibc_interp, glibc_interp_new):
        return False
    
    # 修补 VS Code Server 目录
    if not patch_dir(serverdir_path, glibc_interp, glibc_interp_new):
        return False
    
    # 修补所有扩展
    if not patch_extensions(extjson_path, glibc_interp, glibc_interp_new):
        return False
    
    # 创建跳过检查标记文件
    if not create_skip_check_file():
        return False
    
    # 执行 CLI
    log_info(f"执行CLI: {realcli_path} --version")
    try:
        result = subprocess.run(
            [str(realcli_path), "--version"],
            check=False
        )
        
        if result.returncode == 0:
            log_info("Success")
            return True
        else:
            log_error(f"CLI执行失败，退出码: {result.returncode}")
            return False
    except Exception as e:
        log_error(f"执行CLI失败: {e}", exc_info=True)
        return False


def main() -> None:
    """主函数"""
    global opt_patch_now
    
    # 特殊子命令：纯 ELF 工具功能（不依赖 VSCode Server 目录结构）
    # 用法：
    #   code-latest --list-elf DIR
    #   code-latest --patch-elf DIR OLD_INTERP NEW_INTERP
    if len(sys.argv) >= 2 and sys.argv[1] in ("--list-elf", "--patch-elf"):
        cmd = sys.argv[1]
        if cmd == "--list-elf":
            if len(sys.argv) < 3:
                print("用法: code --list-elf DIR", file=sys.stderr)
                raise SystemExit(1)
            # 如果已经在 VSCode Server 目录中使用，可以自动利用 glibc_interp_new 进行排除
            # 否则退化为不过滤（与 elf_core 默认行为一致）
            try:
                # 尝试初始化路径获取 glibc_interp_new（不要求成功）
                setup_paths()
                list_interpreters(sys.argv[2], glibc_interp_new)
            except Exception:
                list_interpreters(sys.argv[2], None)
            raise SystemExit(0)
        elif cmd == "--patch-elf":
            if len(sys.argv) < 5:
                print("用法: code --patch-elf DIR OLD_INTERP NEW_INTERP [--no-backup]", file=sys.stderr)
                raise SystemExit(1)
            # patch_dir_interpreters 内部会自动排除 NEW_INTERP 的所有父目录
            create_backup = "--no-backup" not in sys.argv
            patch_dir_interpreters(sys.argv[2], sys.argv[3], sys.argv[4], create_backup=create_backup)
            raise SystemExit(0)

    # 初始化路径（VSCode Server 场景）
    try:
        setup_paths()
    except Exception as e:
        print(f"ERROR: 初始化路径失败: {e}", file=sys.stderr)
        sys.exit(1)
    
    # 检查是否为立即修补模式
    if len(sys.argv) == 2 and sys.argv[1] == "--patch-now":
        opt_patch_now = True
        setup_logging(patchlog_path)
        
        # 记录命令行参数
        log_info(f"ARG[0] = {sys.argv[0]}")
        log_info(f"ARG[1] = {sys.argv[1]}")
        
        success = patch_now()
        raise SystemExit(0 if success else 1)
    
    # 设置日志
    setup_logging(patchlog_path)
    
    # 记录所有命令行参数
    for i, arg in enumerate(sys.argv):
        log_info(f"ARG[{i}] = {arg}")

    # 初次修补：CLI / server / extensions
    if not patch_cli(realcli_path, glibc_interp, glibc_interp_new):
        raise SystemExit(1)

    if not patch_dir(serverdir_path, glibc_interp, glibc_interp_new):
        raise SystemExit(1)

    if not patch_extensions(extjson_path, glibc_interp, glibc_interp_new):
        raise SystemExit(1)

    if not create_skip_check_file():
        raise SystemExit(1)

    # fork：子进程负责监控，父进程 exec 到真实 CLI（对齐 C 版本行为）
    parent_pid = os.getpid()
    pid = os.fork()

    if pid == 0:
        # child
        os.setsid()
        rc = monitor_loop(extjson_path, glibc_interp, glibc_interp_new, parent_pid)
        os._exit(rc)

    # parent: exec
    try:
        os.execv(str(realcli_path), sys.argv)
    except Exception as e:
        log_error(f"execv失败: {realcli_path}: {e}", exc_info=True)
        raise SystemExit(1)


if __name__ == "__main__":
    main()