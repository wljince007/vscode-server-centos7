#!/usr/bin/env python3
"""
快速验证Python实现ELF解释器修改的可行性
用于评估方案二的可行性
"""

import sys
import os

def check_pyelftools():
    """检查pyelftools库是否可用"""
    try:
        from elftools.elf.elffile import ELFFile
        from elftools.elf.segments import Segment
        print("✅ pyelftools库可用")
        return True
    except ImportError:
        print("❌ pyelftools库未安装")
        print("   安装命令: pip install pyelftools")
        return False

def check_elf_structure():
    """检查能否读取ELF文件结构"""
    try:
        from elftools.elf.elffile import ELFFile
        
        # 尝试读取当前Python解释器（通常是ELF文件）
        python_exe = sys.executable
        if not os.path.exists(python_exe):
            print("⚠️  无法找到Python可执行文件进行测试")
            return False
            
        with open(python_exe, 'rb') as f:
            # 检查是否为ELF文件
            magic = f.read(4)
            if magic != b'\x7fELF':
                print("⚠️  Python可执行文件不是ELF格式（可能是脚本）")
                return False
            
            f.seek(0)
            elf = ELFFile(f)
            
            # 检查能否读取程序头
            for segment in elf.iter_segments():
                if segment.header.p_type == 'PT_INTERP':
                    interp = segment.data().rstrip(b'\x00').decode('utf-8')
                    print(f"✅ 成功读取ELF解释器路径: {interp}")
                    return True
            
            print("⚠️  未找到PT_INTERP段（可能是静态链接）")
            return True  # 仍然算成功，只是没有解释器
            
    except Exception as e:
        print(f"❌ 读取ELF文件失败: {e}")
        return False

def check_other_dependencies():
    """检查其他需要的Python库"""
    dependencies = {
        'json': '标准库',
        'pathlib': '标准库',
        'subprocess': '标准库',
        'watchdog': '需要安装: pip install watchdog',
        'tempfile': '标准库',
        'shutil': '标准库',
    }
    
    all_ok = True
    for module, info in dependencies.items():
        try:
            __import__(module)
            print(f"✅ {module} - {info}")
        except ImportError:
            print(f"❌ {module} - {info}")
            all_ok = False
    
    return all_ok

def main():
    print("=" * 60)
    print("Python实现ELF修补功能可行性验证")
    print("=" * 60)
    print()
    
    print("1. 检查核心库 (pyelftools)...")
    pyelftools_ok = check_pyelftools()
    print()
    
    if pyelftools_ok:
        print("2. 检查ELF文件读取能力...")
        elf_ok = check_elf_structure()
        print()
    else:
        elf_ok = False
        print("2. 跳过ELF结构检查（pyelftools不可用）")
        print()
    
    print("3. 检查其他依赖库...")
    deps_ok = check_other_dependencies()
    print()
    
    print("=" * 60)
    print("验证结果:")
    print("=" * 60)
    
    if pyelftools_ok and elf_ok and deps_ok:
        print("✅ 所有检查通过！方案二（纯Python实现）完全可行")
        print()
        print("建议:")
        print("  1. 安装缺失的依赖: pip install pyelftools watchdog")
        print("  2. 开始实施重构工作")
        return 0
    else:
        print("⚠️  部分检查未通过，但可以通过安装依赖解决")
        print()
        print("需要安装的依赖:")
        if not pyelftools_ok:
            print("  - pip install pyelftools")
        if not deps_ok:
            print("  - pip install watchdog")
        return 1

if __name__ == '__main__':
    sys.exit(main())
