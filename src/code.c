/*
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or (at
 *  your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful, but
 *  WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 *  General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * VS Code Server 二进制文件修补工具
 * 
 * 功能说明：
 * 1. 修改 VS Code Server 及其扩展的 ELF 二进制文件的解释器路径
 * 2. 将系统 glibc 解释器路径替换为自定义路径（通常用于 CentOS 7 等旧系统）
 * 3. 监控扩展目录变化，自动修补新安装的扩展
 * 4. 支持立即修补模式（--patch-now）和后台监控模式
 */

#define _GNU_SOURCE  // 启用 GNU 扩展功能
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>      // 文件树遍历
#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>   // epoll I/O 多路复用
#include <sys/inotify.h> // 文件系统监控
#include <sys/mman.h>    // 内存映射
#include <sys/stat.h>
#include <sys/wait.h>
#include <libfastjson/json.h>
#include <libpatchelf/libpatchelf.h>

// 错误日志宏：自动记录文件名、函数名、行号和错误信息
#define E(...) \
    E_(__FILE__, __FUNCTION__, __LINE__, errno, __VA_ARGS__)

// inotify 事件缓冲区大小
#define INOBUFLEN (sizeof(struct inotify_event) + NAME_MAX + 1)

// 备份文件扩展名
#define BAKEXT ".patchbak"
// 临时文件扩展名
#define TMPEXT ".patchtmp"

// 根据 CPU 架构定义库目录和解释器名称
#if defined(__i386__)
#   define LIBDIR "/lib"
#   define INTERP "ld-linux.so.2"
#elif defined(__x86_64__)
#   define LIBDIR "/lib64"
#   define INTERP "ld-linux-x86-64.so.2"
#elif defined(__arm__)
#   define LIBDIR "/lib"
#   define INTERP "ld-linux-armhf.so.3"
#elif defined(__aarch64__)
#   define LIBDIR "/lib"
#   define INTERP "ld-linux-aarch64.so.1"
#else
#   error "Unsupported CPU architecture"
#endif

// 全局变量
static int opt_patch_now = 0;              // 是否立即修补模式标志
static FILE *logfp = NULL;                  // 日志文件指针
static const char *glibc_interp = LIBDIR "/" INTERP;  // 原始 glibc 解释器路径
static char glibc_interp_new[PATH_MAX];     // 新的 glibc 解释器路径
static char serverdir_path[PATH_MAX];      // VS Code Server 目录路径
static char extdir_path[PATH_MAX];         // 扩展目录路径
static char extjson_path[PATH_MAX];        // 扩展列表 JSON 文件路径
static char realcli_path[PATH_MAX];        // 真实的 CLI 可执行文件路径
static char patchlog_path[PATH_MAX];        // 修补日志文件路径


/**
 * 错误日志输出函数（内部实现）
 * 
 * @param filename 源文件名
 * @param funcname 函数名
 * @param line 行号
 * @param errnum 错误号（errno）
 * @param fmt 格式化字符串
 * @param ... 可变参数
 */
static void E_(const char *filename, const char *funcname, long line,
               int errnum, const char *fmt, ...)
{
    va_list args;
    time_t t = time(NULL);
    char *errmsg, *stime = ctime(&t);
    FILE *fp = logfp ? logfp : stderr;  // 优先使用日志文件，否则使用 stderr

    va_start(args, fmt);

    // 输出时间戳
    if (stime) {
        stime[strlen(stime)-1] = '\0';  // 移除换行符
        fprintf(fp, "%s ", stime);
    }

    // 输出位置信息：文件名:函数名():行号
    fprintf(fp, "[%s:%s():%lu] ", filename, funcname, line);
    vfprintf(fp, fmt, args);

    // 如果有错误号，输出对应的错误信息
    if (errnum && (errmsg = strerror(errnum))) {
        fprintf(fp, ": %s", errmsg);
    }

    fputc('\n', fp);
    fflush(fp);
    errno = 0;  // 清除错误号
    va_end(args);
}


/**
 * 分割路径为目录名和文件名
 * 
 * @param path 完整路径
 * @param dname 输出：目录名
 * @param bname 输出：文件名
 * @return 成功返回 0，失败返回 -1
 */
static int split_path(const char *path, char *dname, char *bname) {
    int ret = -1;
    size_t path_len;
    char tmp[PATH_MAX], *dname_, *bname_;

    // 检查路径长度
    if ((path_len = strlen(path)) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("strlen(): %s", path);
        goto end;
    }

    // 获取目录名（dirname 会修改字符串，所以需要复制）
    memcpy(tmp, path, path_len + 1);
    if (!(dname_ = dirname(tmp))) {
        E("dirname()", tmp);
        goto end;
    }
    memcpy(dname, dname_, strlen(dname_) + 1);

    // 获取文件名（basename 也会修改字符串，需要重新复制）
    memcpy(tmp, path, path_len + 1);
    if (!(bname_ = basename(tmp))) {
        E("basename()", tmp);
        goto end;
    }
    memcpy(bname, bname_, strlen(bname_) + 1);

    ret = 0;

end:
    return ret;
}

/**
 * 检查字符串是否以指定后缀结尾
 * 
 * @param s 源字符串
 * @param sfx 后缀字符串
 * @return 匹配返回非零值，否则返回 0
 */
static int str_ends_with(const char *s, const char *sfx) {
    int sl = strlen(s), sfxl = strlen(sfx);
    return sl >= sfxl && !strcmp(s + (sl - sfxl), sfx);
}


/**
 * 初始化所有路径变量
 * 从当前可执行文件路径解析出各种需要的路径
 * 
 * @return 成功返回 0，失败返回 -1
 */
static int setup_paths(void)
{
    static const char *selfexe_link = "/proc/self/exe";  // Linux 下获取当前可执行文件路径的符号链接
    int ret = -1;
    ssize_t siz;
    char ch, commit_id[41] = {0}, selfexe[PATH_MAX] = {0};
    char dname[PATH_MAX], fname[PATH_MAX];

    // 读取当前可执行文件的真实路径
    siz = readlink(selfexe_link, selfexe, PATH_MAX - 1);
    if (siz < 0) {
        E("readlink(): %s", selfexe_link);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("readlink(): %s", selfexe_link);
        goto end;
    }

    // 分割路径为目录名和文件名
    if (split_path(selfexe, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    // 从文件名中提取 commit ID（格式：code-<40位hex>）
    if (sscanf(fname, "code-%40[0-9a-f]%c", commit_id, &ch) != 1) {
        errno = EINVAL;
        E("error: %s: unknown commit_id", fname);
        goto end;
    }

    // 构建 VS Code Server 目录路径：<目录>/cli/servers/Stable-<commit_id>/server
    siz = snprintf(serverdir_path, PATH_MAX,
                   "%s/cli/servers/Stable-%s/server", dname, commit_id);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    // 构建扩展目录路径：<目录>/extensions
    siz = snprintf(extdir_path, PATH_MAX, "%s/extensions", dname);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    // 构建扩展列表 JSON 文件路径：<目录>/extensions/extensions.json
    siz = snprintf(extjson_path, PATH_MAX, "%s/extensions/extensions.json",
                   dname);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    // 构建新的 glibc 解释器路径：<目录>/gnu/<解释器名>
    siz = snprintf(glibc_interp_new, PATH_MAX, "%s/gnu/%s", dname, INTERP);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    // 构建真实的 CLI 可执行文件路径：<目录>/<文件名>-cli
    siz = snprintf(realcli_path, PATH_MAX, "%s/%s-cli", dname, fname);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    // 构建修补日志文件路径：<目录>/patch.log
    siz = snprintf(patchlog_path, PATH_MAX, "%s/patch.log", dname);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    ret = 0;

end:
    return ret;
}


/**
 * 打开日志文件
 * 
 * @return 成功返回 0，失败返回 -1
 */
static int setup_logfp(void)
{
    int ret = -1;

    // 以追加模式打开日志文件
    if ((logfp = fopen(patchlog_path, "a")) == NULL) {
        E("fopen(): %s", patchlog_path);
        goto end;
    }

    ret = 0;

end:
    return ret;
}

/**
 * 修补单个 ELF 文件，将其解释器路径替换为新的 glibc 解释器
 * 
 * @param fpath 文件路径
 * @param sb 文件状态信息
 * @return 成功返回 0，跳过返回 1，失败返回 -1
 */
static int patch_file(const char *fpath, const struct stat *sb)
{
    static const char elfmagic[] = {'\x7f', 'E', 'L', 'F'};  // ELF 文件魔数

    char interpreter[PATH_MAX], tmppath[PATH_MAX], bakpath[PATH_MAX];
    char dname[PATH_MAX], fname[PATH_MAX];
    char buff[4] = {0};
    int ret = -1, fd = -1, siz;

    // 跳过备份文件和临时文件
    if (str_ends_with(fpath, BAKEXT) || str_ends_with(fpath, TMPEXT)) {
        ret = 1;
        goto end;
    }

    // 检查是否为普通文件且大小足够（至少 4 字节用于检查 ELF 魔数）
    if (!S_ISREG(sb->st_mode) || sb->st_size <= 4) {
        ret = 1;
        goto end;
    }

    // 打开文件读取前 4 字节检查是否为 ELF 文件
    if ((fd = open(fpath, O_RDONLY)) < 0) {
        E("open(): %s", fpath);
        goto end;
    }

    if (read(fd, buff, 4) <= 0) {
        E("read(): %s", fpath);
        goto end;
    }

    close(fd);
    fd = -1;

    // 检查 ELF 魔数
    if (memcmp(buff, elfmagic, 4) != 0) {
        // 不是 ELF 文件，跳过
        ret = 1;
        goto end;
    }

    // 分割路径
    if (split_path(fpath, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    // 构建临时文件路径：<目录>/.<文件名>.patchtmp
    siz = snprintf(tmppath, PATH_MAX, "%s/.%s%s", dname, fname, TMPEXT);
    if (siz < 0) {
        E("snprintf(): %s", fpath);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", fpath);
        goto end;
    }

    // 构建备份文件路径：<目录>/.<文件名>.patchbak
    siz = snprintf(bakpath, PATH_MAX, "%s/.%s%s", dname, fname, BAKEXT);
    if (siz < 0) {
        E("snprintf(): %s", fpath);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", fpath);
        goto end;
    }

    // 如果存在备份文件，先恢复（可能之前修补失败）
    if (access(bakpath, F_OK) == 0) {
        if (rename(bakpath, fpath) < 0) {
            E("rename(): %s => %s", bakpath, fpath);
            goto end;
        }
    }

    // 获取当前文件的解释器路径
    if (patchelf_get_interpreter(fpath, interpreter, PATH_MAX, FALSE) < 0) {
        // 可能是静态链接的二进制文件，没有解释器
        ret = 1;
        goto end;
    }

    // 检查解释器是否匹配需要替换的 glibc 解释器
    if (strncmp(glibc_interp, interpreter, PATH_MAX) != 0) {
        // 解释器不匹配，不需要修补
        ret = 1;
        goto end;
    }

    // 开始修补：将解释器路径替换为新路径
    errno = 0;
    E("Patching %s ...", fpath);

    // 使用 patchelf 设置新的解释器路径，输出到临时文件
    if (patchelf_set_interpreter(fpath, tmppath, glibc_interp_new, TRUE)) {
        goto end;
    }

    // 将原文件重命名为备份文件
    if (rename(fpath, bakpath) < 0) {
        E("rename(): %s => %s", fpath, bakpath);
        goto end;
    }

    // 将临时文件重命名为原文件名
    if (rename(tmppath, fpath) < 0) {
        E("rename(): %s => %s", tmppath, fpath);
        goto end;
    }

    ret = 0;

end:
    if (fd >= 0) {
        close(fd);
    }

    return ret;
}


/**
 * nftw 回调函数：遍历文件树时对每个文件调用 patch_file
 * 
 * @param fpath 文件路径
 * @param sb 文件状态信息
 * @param type 文件类型（未使用）
 * @param ftwbuf FTW 结构（未使用）
 * @return 总是返回 0（继续遍历）
 */
static inline int patch_file_ftw(const char *fpath, const struct stat *sb,
                                 int, struct FTW *)
{
    patch_file(fpath, sb);
    return 0;
}

/**
 * 检查路径是否已经被修补过
 * 通过检查是否存在 .patched 标记文件来判断
 * 
 * @param path 要检查的路径
 * @return 已修补返回 0，未修补返回 -1
 */
static int check_patched(const char *path)
{
    int ret = -1, fd = -1, siz;
    char abspath[PATH_MAX], patched[PATH_MAX], path_prev[PATH_MAX] = {0};
    char dname[PATH_MAX], fname[PATH_MAX];

    // 立即修补模式跳过检查
    if (opt_patch_now) {
        goto end;
    }

    // 获取绝对路径
    if (!realpath(path, abspath)) {
        E("realpath(): %s", path);
        goto end;
    }

    // 分割路径
    if (split_path(path, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    // 构建标记文件路径：<目录>/.<文件名>.patched
    siz = snprintf(patched, PATH_MAX, "%s/.%s.patched", dname, fname);
    if (siz < 0) {
        E("snprintf(): %s", path);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", path);
        goto end;
    }

    // 尝试打开标记文件
    if ((fd = open(patched, O_RDONLY)) < 0) {
        if (errno != ENOENT) {
            E("open(): %s", patched);
        }
        goto end;
    }

    // 读取之前保存的路径
    if (read(fd, path_prev, PATH_MAX) <= 0) {
        E("read(): %s", patched);
        goto end;
    }

    // 比较路径是否一致（路径可能改变，如符号链接）
    if (strncmp(abspath, path_prev, PATH_MAX) != 0) {
        goto end;
    }

    ret = 0;  // 已修补

end:
    if (fd >= 0) {
        close(fd);
    }

    return ret;
}

/**
 * 设置路径为已修补状态
 * 创建 .patched 标记文件，保存绝对路径
 * 
 * @param path 要标记的路径
 * @return 成功返回 0，失败返回 -1
 */
static int set_patched(const char *path)
{
    int ret = -1, fd = -1, siz;
    ssize_t abspath_size;
    char abspath[PATH_MAX], patched[PATH_MAX];
    char dname[PATH_MAX], fname[PATH_MAX];

    // 获取绝对路径
    if (!realpath(path, abspath)) {
        E("realpath(): %s", path);
        goto end;
    }

    abspath_size = strlen(abspath);

    // 分割路径
    if (split_path(path, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    // 构建标记文件路径：<目录>/.<文件名>.patched
    siz = snprintf(patched, PATH_MAX, "%s/.%s.patched", dname, fname);
    if (siz < 0) {
        E("snprintf(): %s", path);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", path);
        goto end;
    }

    // 创建标记文件并写入绝对路径
    if ((fd = open(patched, O_CREAT | O_TRUNC | O_WRONLY,
                   S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)) < 0) {
        E("open(): %s", patched);
        goto end;
    }

    if (write(fd, abspath, abspath_size) != abspath_size) {
        E("write(): %s", patched);
        goto end;
    }

    ret = 0;

end:
    if (fd >= 0) {
        close(fd);
    }

    return ret;
}


/**
 * 修补目录中的所有 ELF 文件
 * 递归遍历目录，修补所有匹配的 ELF 文件
 * 
 * @param dirpath 目录路径
 * @return 成功返回 0，失败返回 -1
 */
static int patch_dir(const char *dirpath)
{
    int ret = -1;

    // 检查是否已经修补过
    if (check_patched(dirpath) == 0) {
        ret = 0;
        goto end;
    }

    // 使用 nftw 递归遍历目录，对每个文件调用 patch_file_ftw
    // FTW_PHYS: 不跟随符号链接
    if (nftw(dirpath, patch_file_ftw, 20, FTW_PHYS) < 0) {
        E("nftw(): %s", dirpath);
        goto end;
    }

    // 标记目录为已修补
    if (set_patched(dirpath) < 0) {
        goto end;
    }

    ret = 0;

end:
    return ret;
}

/**
 * 修补 CLI 可执行文件
 * 
 * @param cli_path CLI 文件路径
 * @return 成功返回 0，失败返回 -1
 */
static int patch_cli(char *cli_path)
{
    struct stat sb;
    int ret = -1;

    // 检查是否已经修补过
    if (check_patched(cli_path) == 0) {
        ret = 0;
        goto end;
    }

    // 获取文件状态信息
    if (stat(cli_path, &sb) < 0) {
        E("stat(): %s", cli_path);
        goto end;
    }

    // 修补文件
    if (patch_file(cli_path, &sb) < 0) {
        goto end;
    }

    // 标记为已修补
    if (set_patched(cli_path) < 0) {
        goto end;
    }

    ret = 0;

end:
    return ret;
}


/**
 * 修补所有扩展目录
 * 从 extensions.json 文件中读取扩展列表，然后修补每个扩展目录
 * 
 * @param extjson_path 扩展列表 JSON 文件路径
 * @return 成功返回 0，失败返回 -1
 */
static int patch_extensions(char *extjson_path)
{
    int ret = -1, fd = -1, n_ext, i;
    struct stat sb;
    char *json_buff = NULL;
    struct fjson_object *parsed_json = NULL;

    // 确保扩展目录存在
    if (stat(extdir_path, &sb) < 0 &&
            mkdir(extdir_path, S_IRWXU | S_IRWXG | S_IRWXO) < 0) {
        E("mkdir(): %s", extdir_path);
        goto end;
    }

    // 打开或创建扩展列表 JSON 文件
    if ((fd = open(extjson_path, O_CREAT | O_RDONLY,
                   S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)) < 0) {
        E("open(): %s", extjson_path);
        goto end;
    }

    // 获取文件大小
    if (fstat(fd, &sb) == -1) {
        E("fstat(): %s", extjson_path);
        goto end;
    }

    // 跳过空文件
    if (!sb.st_size) {
        ret = 0;
        goto end;
    }

    // 使用内存映射读取 JSON 文件
    if ((json_buff = mmap(NULL, sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0))
            == MAP_FAILED) {
        E("mmap(): %s", extjson_path);
        goto end;
    }

    // 解析 JSON
    if (!(parsed_json = fjson_tokener_parse(json_buff))) {
        E("fjson_tokener_parse(): invalid JSON");
        goto end;
    }

    // 获取扩展数量
    n_ext = fjson_object_array_length(parsed_json);

    // 遍历每个扩展
    for (i = 0; i < n_ext; i++) {
        const char *dirpath;
        struct fjson_object *extension, *location, *path;

        // 获取扩展对象
        if (!(extension = fjson_object_array_get_idx(parsed_json, i))) {
            continue;
        }

        // 获取 location 字段
        if (!fjson_object_object_get_ex(extension, "location", &location)) {
            continue;
        }

        // 获取 path 字段
        if (!fjson_object_object_get_ex(location, "path", &path)) {
            continue;
        }

        // 获取扩展目录路径并修补
        if (!(dirpath = fjson_object_get_string(path))) {
            continue;
        }
        patch_dir(dirpath);
    }

    ret = 0;

end:
    // 清理资源
    if (parsed_json) {
        fjson_object_put(parsed_json);
    }

    if (json_buff) {
        munmap(json_buff, sb.st_size);
    }

    if (fd >= 0) {
        close(fd);
    }

    return ret;
}


/**
 * 创建跳过服务器要求检查的标记文件
 * VS Code Server 会检查此文件是否存在，如果存在则跳过某些检查
 * 
 * @return 成功返回 0，失败返回 -1
 */
static int create_skip_check_file(void)
{
    static const char *path = "/tmp/vscode-skip-server-requirements-check";
    int ret = -1, fd = -1;

    // 创建标记文件（如果不存在）
    if ((fd = open(path, O_CREAT | O_RDONLY,
                   S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)) < 0) {
        E("open(): %s", path);
        goto end;
    }

    ret = 0;

end:
    if (fd >= 0) {
        close(fd);
    }

    return ret;
}

/**
 * 监控循环：监控扩展列表文件的变化，自动修补新扩展
 * 使用 epoll 和 inotify 实现高效的文件系统监控
 * 
 * @param pipe_fd 管道文件描述符（用于检测父进程退出）
 * @return 成功返回 0，失败返回 -1
 */
static int monitor_loop(int pipe_fd)
{
    struct epoll_event epoll_ev = {0};
    int ret = -1, epoll_fd = -1, inotify_fd = -1, inotify_wd = -1;

    // 创建 epoll 实例
    if ((epoll_fd = epoll_create1(0)) < 0) {
        E("epoll_create1()");
        goto end;
    }

    // 初始化 inotify
    if ((inotify_fd = inotify_init()) < 0) {
        E("inotify_init()");
        goto end;
    }

    // 监控扩展列表 JSON 文件的写入关闭事件
    if ((inotify_wd = inotify_add_watch(inotify_fd, extjson_path,
                                        IN_CLOSE_WRITE)) < 0) {
        E("inotify_add_watch()");
        goto end;
    }

    // 将 inotify 文件描述符添加到 epoll
    epoll_ev.events = EPOLLIN | EPOLLHUP | EPOLLERR;
    epoll_ev.data.fd = inotify_fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, inotify_fd, &epoll_ev) == -1) {
        E("epoll_ctl()");
        goto end;
    }

    // 将管道文件描述符添加到 epoll（仅监控挂起和错误事件）
    epoll_ev.events = EPOLLHUP | EPOLLERR;
    epoll_ev.data.fd = pipe_fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, pipe_fd, &epoll_ev) == -1) {
        E("epoll_ctl()");
        goto end;
    }

    // 事件循环
    for (;;) {
        struct epoll_event events[2];
        char buf[INOBUFLEN];
        int i, nfds;

        // 等待事件（无限期阻塞）
        if ((nfds = epoll_wait(epoll_fd, events, 2, -1)) < 0) {
            E("epoll_wait()");
            goto end;
        }

        // 处理事件
        for (i = 0; i < nfds; i++) {
            // 检查父进程是否退出（管道关闭）
            if (events[i].data.fd == pipe_fd && events[0].events & EPOLLHUP) {
                ret = 0;
                goto end;
            }

            // 检查错误事件
            if (events[0].events & EPOLLHUP || events[0].events & EPOLLERR) {
                E("epoll()");
                goto end;
            }

            // 处理扩展列表文件变化
            if (events[i].data.fd == inotify_fd &&
                events[0].events & EPOLLIN) {
                read(inotify_fd, buf, INOBUFLEN);  // 读取事件（清空缓冲区）
                sleep(5);  // 等待文件写入完成
                patch_extensions(extjson_path);  // 修补新扩展
            }
        }
    }

end:
    // 清理资源
    if (inotify_wd >= 0 && inotify_fd >= 0) {
        inotify_rm_watch(inotify_fd, inotify_wd);
    }

    if (inotify_fd >= 0) {
        close(inotify_fd);
    }

    if (pipe_fd >= 0) {
        close(pipe_fd);
    }

    if (epoll_fd >= 0) {
        close(epoll_fd);
    }

    return ret;
}


/**
 * 立即修补模式：修补所有文件后执行 CLI 并等待其退出
 * 
 * @return 成功返回 EXIT_SUCCESS，失败返回 EXIT_FAILURE
 */
static int patch_now(void)
{
    pid_t child;
    int status, exitcode;
    char *argv[] = {realcli_path, "--version", 0};

    // 修补 CLI 可执行文件
    if (patch_cli(realcli_path) < 0) {
        return EXIT_FAILURE;
    }

    // 修补 VS Code Server 目录
    if (patch_dir(serverdir_path) < 0) {
        return EXIT_FAILURE;
    }

    // 修补所有扩展
    if (patch_extensions(extjson_path) < 0) {
        return EXIT_FAILURE;
    }

    // 创建跳过检查标记文件
    if (create_skip_check_file() < 0) {
        return EXIT_FAILURE;
    }

    // 创建子进程执行 CLI
    child = fork();
    if (child < 0) {
        E("fork()");
        return EXIT_FAILURE;
    } else if (child == 0) {
        // 子进程：执行 CLI
        execv(realcli_path, argv);
        E("execv(): %s", realcli_path);
        _exit(EXIT_FAILURE);
    }

    // 父进程：等待子进程退出
    if (waitpid(child, &status, 0) < 0) {
        E("waitpid()");
        return EXIT_FAILURE;
    }

    // 检查子进程退出状态
    if (WIFEXITED(status)) {
        exitcode = WEXITSTATUS(status);
        if (exitcode != 0) {
            errno = 0;
            E("Failure: cli failed with exit code %d", exitcode);
        }
    } else if (WIFSIGNALED(status)) {
        errno = 0;
        E("Failure: cli exited with signal %d", WTERMSIG(status));
    } else {
        errno = 0;
        E("Failure: cli waitpid() status %d", status);
    }

    errno = 0;
    E("Success");
    return EXIT_SUCCESS;
}


/**
 * 主函数
 * 
 * 工作流程：
 * 1. 初始化路径
 * 2. 如果指定了 --patch-now，执行立即修补模式并退出
 * 3. 否则：
 *    a. 设置日志文件
 *    b. 修补 CLI、Server 目录和扩展
 *    c. 创建跳过检查标记文件
 *    d. 创建管道并 fork 子进程
 *    e. 子进程：监控扩展列表文件变化
 *    f. 父进程：执行真实的 CLI 程序
 * 
 * @param argc 命令行参数个数
 * @param argv 命令行参数数组
 * @return 成功返回 EXIT_SUCCESS，失败返回 EXIT_FAILURE
 */
int main(int argc, char **argv)
{
    int i;
    int pipefd[2];
    pid_t child;

    // 初始化所有路径变量
    if (setup_paths()) {
        return EXIT_FAILURE;
    }

    // 检查是否为立即修补模式
    if (argc == 2 && strcmp(argv[1], "--patch-now") == 0) {
        opt_patch_now = 1;
        return patch_now();
    }

    // 设置日志文件
    if (setup_logfp()) {
        return EXIT_FAILURE;
    }

    // 记录所有命令行参数
    for (i = 0; i < argc; i++) {
        errno = 0;
        E("ARG[%d] = %s", i, argv[i]);
    }

    // 修补 CLI 可执行文件
    if (patch_cli(realcli_path) < 0) {
        return EXIT_FAILURE;
    }

    // 修补 VS Code Server 目录
    if (patch_dir(serverdir_path) < 0) {
        return EXIT_FAILURE;
    }

    // 修补所有扩展
    if (patch_extensions(extjson_path) < 0) {
        return EXIT_FAILURE;
    }

    // 创建跳过检查标记文件
    if (create_skip_check_file() < 0) {
        return EXIT_FAILURE;
    }

    // 创建管道用于父子进程通信
    if (pipe(pipefd) == -1) {
        E("pipe()");
        return EXIT_FAILURE;
    }

    // 创建子进程
    child = fork();

    if (child < 0) {
        E("fork()");
        return EXIT_FAILURE;
    } else if (child == 0) {
        // 子进程：关闭写端，进入监控循环
        close(pipefd[1]);
        return monitor_loop(pipefd[0]);
    }

    // 父进程：关闭读端，执行真实的 CLI 程序
    close(pipefd[0]);
    execv(realcli_path, argv);
    E("execv(): %s", realcli_path);
    _exit(EXIT_FAILURE);
}
