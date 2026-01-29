# Python 版本构建说明

本项目已重构为 Python 实现（方案二），不再需要编译 C/C++ 代码。

## 依赖要求

### 系统依赖
- Python 3.6 或更高版本
- pip（Python 包管理器）
- **patchelf** 命令行工具（必需，用于修改 ELF 解释器路径）
  - CentOS/RHEL: `yum install patchelf` 或从源码编译
  - 源码: https://github.com/NixOS/patchelf

### Python 包依赖
- `pyelftools==0.32` - ELF 文件解析库
- `watchdog==2.3.1` - 文件系统监控库

## 安装依赖

### 方法一：使用 pip 安装（推荐）

```bash
# 使用代理（如果需要）
export HTTP_PROXY=http://127.0.0.1:47890

# 安装依赖
pip3 install -r requirements.txt

# 或者使用 --user 安装到用户目录（不需要 root 权限）
pip3 install --user -r requirements.txt
```

### 方法二：手动安装

```bash
pip3 install pyelftools==0.32 watchdog==2.3.1
```

## 构建流程

Python 版本的构建流程已集成到 Makefile 中：

```bash
# 完整构建（包括下载依赖、构建工具链、打包）
make

# 仅构建 Python 版本代码（不编译工具链）
make code-py

# 清理构建产物
make clean
```

## 构建产物

构建完成后，会在 `builddir.<ARCH>/vscode-server/` 目录下生成：

- `code-<commit_id>` - Python 主程序（elf_patcher.py 的副本）
- `code-<commit_id>-cli` - VS Code CLI 可执行文件
- `elf_core.py` - ELF 修补核心模块
- `cli/servers/Stable-<commit_id>/server/` - VS Code Server
- `gnu/` - 自定义 glibc 库目录
- `extensions/` - 扩展目录（运行时创建）

最终打包为：`dist/vscode-server_<VERSION>_<ARCH>.tar.gz`

## 使用方式

使用方式与 C 版本完全相同：

```bash
# 解压
tar xzf vscode-server_*.tar.gz -C ~/.vscode-server --strip-components 1

# 立即修补模式
~/.vscode-server/code-latest --patch-now

# 正常使用（会自动修补并启动监控）
~/.vscode-server/code-latest <args>
```

## 与 C 版本的差异

1. **无需编译工具链**：Python 版本不需要编译 glibc、GCC 等工具链（但仍需要工具链来构建 glibc 库）
2. **依赖管理**：需要安装 Python 依赖包
3. **性能**：对于文件修补场景，性能差异可忽略
4. **可维护性**：纯 Python 实现，更易于维护和扩展

## 故障排查

### 问题：找不到 pyelftools 或 watchdog

**解决方案**：
```bash
pip3 install -r requirements.txt
```

### 问题：Python 版本过低

**检查版本**：
```bash
python3 --version  # 需要 >= 3.6
```

### 问题：权限错误

**解决方案**：使用 `--user` 安装到用户目录
```bash
pip3 install --user -r requirements.txt
```

### 问题：代理设置

**解决方案**：设置环境变量
```bash
export HTTP_PROXY=http://127.0.0.1:47890
export HTTPS_PROXY=http://127.0.0.1:47890
pip3 install -r requirements.txt
```

## 开发说明

### 文件结构

```
src/
├── elf_core.py      # ELF 修补核心逻辑（纯 Python）
└── elf_patcher.py   # 主程序（文件监控、进程管理等）

requirements.txt    # Python 依赖列表
```

### 测试

```bash
# 语法检查
python3 -m py_compile src/elf_core.py src/elf_patcher.py

# 导入测试
python3 -c "import sys; sys.path.insert(0,'src'); import elf_core; print('OK')"
```
