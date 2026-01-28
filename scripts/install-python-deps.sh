#!/bin/bash
# 安装 Python 依赖的辅助脚本

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
REQUIREMENTS_FILE="$PROJECT_ROOT/requirements.txt"

echo "安装 Python 依赖..."

# 检查 Python 版本
if ! command -v python3 &> /dev/null; then
    echo "错误: 未找到 python3，请先安装 Python 3.6 或更高版本"
    exit 1
fi

PYTHON_VERSION=$(python3 --version 2>&1 | awk '{print $2}')
echo "检测到 Python 版本: $PYTHON_VERSION"

# 检查 pip
if ! command -v pip3 &> /dev/null; then
    echo "错误: 未找到 pip3，请先安装 pip"
    echo "CentOS/RHEL 7: sudo yum install python3-pip"
    exit 1
fi

# 检查是否有代理设置
if [ -n "$HTTP_PROXY" ]; then
    echo "使用代理: $HTTP_PROXY"
    export HTTP_PROXY
    export HTTPS_PROXY="$HTTP_PROXY"
fi

# 安装依赖
echo "从 $REQUIREMENTS_FILE 安装依赖..."
if [ -n "$HTTP_PROXY" ]; then
    pip3 install --proxy "$HTTP_PROXY" -r "$REQUIREMENTS_FILE"
else
    pip3 install -r "$REQUIREMENTS_FILE"
fi

echo "Python 依赖安装完成！"

# 验证安装
echo "验证安装..."
python3 -c "import elftools; import watchdog; print('✅ 所有依赖已正确安装')" || {
    echo "❌ 依赖验证失败，请检查安装日志"
    exit 1
}
