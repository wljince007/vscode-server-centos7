# vscode-server-centos7

A specially patched VS Code Server that runs on RHEL/CentOS 7.

## Quick Start

1. Download a tarball from the [Releases](https://github.com/MikeWang000000/vscode-server-centos7/releases) page to your server.

2. Execute the following commands on your server:

    ```bash
    mkdir -p ~/.vscode-server
    tar xzf vscode-server_*.tar.gz -C ~/.vscode-server --strip-components 1
    ~/.vscode-server/code-latest --patch-now
    ```

3. Enjoy!


## Build from Source

### Python 版本（推荐，默认）

本项目已重构为 Python 实现，无需编译 C/C++ 代码。

1. Install YUM dependencies:

    ```bash
    sudo scripts/yum-install.sh
    ```

2. Install Python dependencies:

    ```bash
    pip3 install -r requirements.txt
    # 或使用代理: HTTP_PROXY=http://127.0.0.1:47890 pip3 install -r requirements.txt
    ```

3. Download additional dependencies:

    ```bash
    scripts/download-deps.sh
    ```

4. Start the build process:

    ```bash
    make
    ```

    You can specify the value of `ARCH` to build for different architectures:

    ```bash
    make ARCH=x64
    ```

    ```bash
    make ARCH=arm64
    ```

    ```bash
    make ARCH=armhf
    ```

**Note**: A full build process may take a long time since it involves compiling the glibc and GCC toolchains (for the glibc libraries, not for the patcher itself).

See [PYTHON_BUILD.md](./PYTHON_BUILD.md) for more details about the Python implementation.


## License

**Licenses for this repository:**  
[GNU General Public License v3.0](./LICENSE.txt)

Microsoft Visual Studio Code product license:  
https://code.visualstudio.com/license

Visual Studio Code - Open Source:  
https://github.com/microsoft/vscode/blob/main/LICENSE.txt

libfastjson:  
https://github.com/rsyslog/libfastjson/blob/master/COPYING

PatchELF:  
https://github.com/NixOS/patchelf/blob/master/COPYING

The GNU C Library:  
https://www.gnu.org/software/libc/manual/html_node/Copying.html

The GNU C++ Library:  
https://gcc.gnu.org/onlinedocs/libstdc++/manual/license.html
