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
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <libfastjson/json.h>
#include <libpatchelf/libpatchelf.h>

/* 错误处理宏 - 记录错误信息到日志 */
#define E(...) \
    E_(__FILE__, __FUNCTION__, __LINE__, errno, __VA_ARGS__)

/* inotify事件缓冲区长度 - 用于文件系统监控 */
#define INOBUFLEN (sizeof(struct inotify_event) + NAME_MAX + 1)

/* 备份文件和临时文件的扩展名 */
#define BAKEXT ".patchbak"  /* 备份文件扩展名 */
#define TMPEXT ".patchtmp" /* 临时文件扩展名 */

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

/* 全局变量定义 */
static int opt_patch_now = 0;           /* 立即修补标志 - 如果为1则直接修补并退出 */
static FILE *logfp = NULL;              /* 日志文件指针 */
static const char *glibc_interp = LIBDIR "/" INTERP;  /* 原始glibc解释器路径 */
static char glibc_interp_new[PATH_MAX]; /* 新的glibc解释器路径 */
static char serverdir_path[PATH_MAX];   /* VS Code服务器目录路径 */
static char extdir_path[PATH_MAX];      /* 扩展目录路径 */
static char extjson_path[PATH_MAX];     /* 扩展JSON配置文件路径 */
static char realcli_path[PATH_MAX];     /* 真实CLI路径 */
static char patchlog_path[PATH_MAX];    /* 修补日志文件路径 */


/* 错误处理函数 - 记录详细的错误信息到日志文件
 * 参数:
 *   filename: 源文件名
 *   funcname: 函数名
 *   line: 行号
 *   errnum: 错误码
 *   fmt: 格式化字符串
 *   ...: 可变参数
 */
static void E_(const char *filename, const char *funcname, long line,
               int errnum, const char *fmt, ...)
{
    va_list args;
    time_t t = time(NULL);
    char *errmsg, *stime = ctime(&t);
    FILE *fp = logfp ? logfp : stderr;

    va_start(args, fmt);

    /* 输出时间戳 */
    if (stime) {
        stime[strlen(stime)-1] = '\0';  /* 移除换行符 */
        fprintf(fp, "%s ", stime);
    }

    /* 输出文件位置和格式化信息 */
    fprintf(fp, "[%s:%s():%lu] ", filename, funcname, line);
    vfprintf(fp, fmt, args);

    /* 如果有错误码，输出错误描述 */
    if (errnum && (errmsg = strerror(errnum))) {
        fprintf(fp, ": %s", errmsg);
    }

    fputc('\n', fp);
    fflush(fp);
    errno = 0;  /* 重置errno */
    va_end(args);
}


/* 分割路径函数 - 将路径分解为目录名和文件名
 * 参数:
 *   path: 输入的完整路径
 *   dname: 输出的目录名
 *   bname: 输出的文件名
 * 返回值: 成功返回0，失败返回-1
 */
static int split_path(const char *path, char *dname, char *bname) {
    int ret = -1;
    size_t path_len;
    char tmp[PATH_MAX], *dname_, *bname_;

    /* 检查路径长度是否超过最大限制 */
    if ((path_len = strlen(path)) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("strlen(): %s", path);
        goto end;
    }

    memcpy(tmp, path, path_len + 1);

    /* 获取目录名 */
    if (!(dname_ = dirname(tmp))) {
        E("dirname()", tmp);
        goto end;
    }
    memcpy(dname, dname_, strlen(dname_) + 1);

    /* 重新复制路径，因为dirname会修改原字符串 */
    memcpy(tmp, path, path_len + 1);

    /* 获取文件名 */
    if (!(bname_ = basename(tmp))) {
        E("basename()", tmp);
        goto end;
    }
    memcpy(bname, bname_, strlen(bname_) + 1);

    ret = 0;

end:
    return ret;
}


/* 字符串后缀检查函数 - 检查字符串是否以指定后缀结尾
 * 参数:
 *   s: 要检查的字符串
 *   sfx: 后缀字符串
 * 返回值: 如果以指定后缀结尾返回1，否则返回0
 */
static int str_ends_with(const char *s, const char *sfx) {
    int sl = strlen(s), sfxl = strlen(sfx);
    return sl >= sfxl && !strcmp(s + (sl - sfxl), sfx);
}


/* 设置路径函数 - 初始化所有相关的路径变量
 * 通过读取/proc/self/exe获取当前执行文件路径，然后构建各种相关路径
 * 返回值: 成功返回0，失败返回-1
 */
static int setup_paths(void)
{
    static const char *selfexe_link = "/proc/self/exe";  /* 当前执行文件的符号链接 */
    int ret = -1;
    ssize_t siz;
    char ch, commit_id[41] = {0}, selfexe[PATH_MAX] = {0};  /* commit_id用于存储git提交ID */
    char dname[PATH_MAX], fname[PATH_MAX];

    /* 读取当前执行文件的真实路径 */
    siz = readlink(selfexe_link, selfexe, PATH_MAX - 1);
    if (siz < 0) {
        E("readlink(): %s", selfexe_link);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("readlink(): %s", selfexe_link);
        goto end;
    }

    /* 分割路径获取目录名和文件名 */
    if (split_path(selfexe, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    /* 从文件名中提取提交ID（格式为code-[commit_id]） */
    if (sscanf(fname, "code-%40[0-9a-f]%c", commit_id, &ch) != 1) {
        errno = EINVAL;
        E("error: %s: unknown commit_id", fname);
        goto end;
    }

    /* 构建VS Code服务器目录路径 */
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

    /* 构建扩展目录路径 */
    siz = snprintf(extdir_path, PATH_MAX, "%s/extensions", dname);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    /* 构建扩展JSON配置文件路径 */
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

    /* 构建新的glibc解释器路径 */
    siz = snprintf(glibc_interp_new, PATH_MAX, "%s/gnu/%s", dname, INTERP);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    /* 构建真实CLI路径 */
    siz = snprintf(realcli_path, PATH_MAX, "%s/%s-cli", dname, fname);
    if (siz < 0) {
        E("snprintf(): %s", dname);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", dname);
        goto end;
    }

    /* 构建修补日志文件路径 */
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


/* 设置日志文件函数 - 打开日志文件用于记录修补过程
 * 以追加模式打开patch.log文件
 * 返回值: 成功返回0，失败返回-1
 */
static int setup_logfp(void)
{
    int ret = -1;

    /* 以追加模式打开日志文件 */
    if ((logfp = fopen(patchlog_path, "a")) == NULL) {
        E("fopen(): %s", patchlog_path);
        goto end;
    }

    ret = 0;

end:
    return ret;
}


/* 修补单个文件函数 - 修改ELF文件的解释器路径
 * 参数:
 *   fpath: 要修补的文件路径
 *   sb: 文件状态信息
 * 返回值: 成功返回0，跳过返回1，失败返回-1
 */
static int patch_file(const char *fpath, const struct stat *sb)
{
    static const char elfmagic[] = {'\x7f', 'E', 'L', 'F'};  /* ELF文件魔数 */

    char interpreter[PATH_MAX], tmppath[PATH_MAX], bakpath[PATH_MAX];
    char dname[PATH_MAX], fname[PATH_MAX];
    char buff[4] = {0};
    int ret = -1, fd = -1, siz;

    /* 跳过备份文件和临时文件 */
    if (str_ends_with(fpath, BAKEXT) || str_ends_with(fpath, TMPEXT)) {
        ret = 1;  /* 跳过处理 */
        goto end;
    }

    /* 检查是否为常规文件且大小足够 */
    if (!S_ISREG(sb->st_mode) || sb->st_size <= 4) {
        ret = 1;  /* 跳过处理 */
        goto end;
    }

    /* 打开文件读取ELF魔数 */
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

    /* 检查是否为ELF文件 */
    if (memcmp(buff, elfmagic, 4) != 0) {
        ret = 1;  /* 不是ELF文件，跳过处理 */
        goto end;
    }

    /* 分割路径获取目录名和文件名 */
    if (split_path(fpath, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    /* 构建临时文件路径 */
    siz = snprintf(tmppath, PATH_MAX, "%s/.%s%s", dname, fname, TMPEXT);
    if (siz < 0) {
        E("snprintf(): %s", fpath);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", fpath);
        goto end;
    }

    /* 构建备份文件路径 */
    siz = snprintf(bakpath, PATH_MAX, "%s/.%s%s", dname, fname, BAKEXT);
    if (siz < 0) {
        E("snprintf(): %s", fpath);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", fpath);
        goto end;
    }

    /* 如果存在备份文件，先恢复它 */
    if (access(bakpath, F_OK) == 0) {
        if (rename(bakpath, fpath) < 0) {
            E("rename(): %s => %s", bakpath, fpath);
            goto end;
        }
    }

    /* 获取当前解释器路径 */
    if (patchelf_get_interpreter(fpath, interpreter, PATH_MAX, FALSE) < 0) {
        ret = 1;  /* 可能是静态链接的二进制文件，跳过处理 */
        goto end;
    }

    /* 检查是否已经是目标解释器 */
    if (strncmp(glibc_interp, interpreter, PATH_MAX) != 0) {
        ret = 1;  /* 解释器相同，无需修补 */
        goto end;
    }

    errno = 0;
    E("Patching %s ...", fpath);  /* 记录开始修补 */

    /* 使用patchelf修改解释器路径 */
    if (patchelf_set_interpreter(fpath, tmppath, glibc_interp_new, TRUE)) {
        goto end;
    }

    /* 将原文件重命名为备份文件 */
    if (rename(fpath, bakpath) < 0) {
        E("rename(): %s => %s", fpath, bakpath);
        goto end;
    }

    /* 将临时文件重命名为目标文件 */
    if (rename(tmppath, fpath) < 0) {
        E("rename(): %s => %s", tmppath, fpath);
        goto end;
    }

    ret = 0;  /* 修补成功 */

end:
    if (fd >= 0) {
        close(fd);
    }

    return ret;
}


/* 文件树遍历回调函数 - 用于nftw遍历目录时调用
 * 参数:
 *   fpath: 文件路径
 *   sb: 文件状态信息
 * 返回值: 总是返回0，继续遍历
 */
static inline int patch_file_ftw(const char *fpath, const struct stat *sb,
                                 int, struct FTW *)
{
    patch_file(fpath, sb);  /* 调用patch_file处理单个文件 */
    return 0;
}


/* 检查是否已修补函数 - 检查指定路径是否已经被修补过
 * 通过检查.patched文件来判断
 * 参数:
 *   path: 要检查的路径
 * 返回值: 已修补返回0，未修补返回-1
 */
static int check_patched(const char *path)
{
    int ret = -1, fd = -1, siz;
    char abspath[PATH_MAX], patched[PATH_MAX], path_prev[PATH_MAX] = {0};
    char dname[PATH_MAX], fname[PATH_MAX];

    /* 如果设置了立即修补标志，跳过检查 */
    if (opt_patch_now) {
        goto end;
    }

    /* 获取真实路径 */
    if (!realpath(path, abspath)) {
        E("realpath(): %s", path);
        goto end;
    }

    /* 分割路径 */
    if (split_path(path, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    /* 构建修补标记文件路径 */
    siz = snprintf(patched, PATH_MAX, "%s/.%s.patched", dname, fname);
    if (siz < 0) {
        E("snprintf(): %s", path);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", path);
        goto end;
    }

    /* 尝试打开修补标记文件 */
    if ((fd = open(patched, O_RDONLY)) < 0) {
        if (errno != ENOENT) {
            E("open(): %s", patched);
        }
        goto end;  /* 文件不存在，说明未修补 */
    }

    /* 读取之前修补的路径 */
    if (read(fd, path_prev, PATH_MAX) <= 0) {
        E("read(): %s", patched);
        goto end;
    }

    /* 检查路径是否匹配 */
    if (strncmp(abspath, path_prev, PATH_MAX) != 0) {
        goto end;  /* 路径不匹配，说明需要重新修补 */
    }

    ret = 0;  /* 已经修补过 */

end:
    if (fd >= 0) {
        close(fd);
    }

    return ret;
}


/* 设置已修补标记函数 - 创建.patched文件记录修补状态
 * 参数:
 *   path: 已修补的路径
 * 返回值: 成功返回0，失败返回-1
 */
static int set_patched(const char *path)
{
    int ret = -1, fd = -1, siz;
    ssize_t abspath_size;
    char abspath[PATH_MAX], patched[PATH_MAX];
    char dname[PATH_MAX], fname[PATH_MAX];

    /* 获取真实路径 */
    if (!realpath(path, abspath)) {
        E("realpath(): %s", path);
        goto end;
    }

    abspath_size = strlen(abspath);

    /* 分割路径 */
    if (split_path(path, dname, fname) < 0) {
        E("split_path()");
        goto end;
    }

    /* 构建修补标记文件路径 */
    siz = snprintf(patched, PATH_MAX, "%s/.%s.patched", dname, fname);
    if (siz < 0) {
        E("snprintf(): %s", path);
        goto end;
    } else if (siz >= PATH_MAX) {
        errno = ENAMETOOLONG;
        E("snprintf(): %s", path);
        goto end;
    }

    /* 创建或覆盖修补标记文件 */
    if ((fd = open(patched, O_CREAT | O_TRUNC | O_WRONLY,
                   S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)) < 0) {
        E("open(): %s", patched);
        goto end;
    }

    /* 写入真实路径作为标记 */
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


/* 修补目录函数 - 递归修补目录中的所有ELF文件
 * 使用nftw遍历目录，对所有文件调用patch_file_ftw
 * 参数:
 *   dirpath: 要修补的目录路径
 * 返回值: 成功返回0，失败返回-1
 */
static int patch_dir(const char *dirpath)
{
    int ret = -1;

    /* 检查是否已经修补过 */
    if (check_patched(dirpath) == 0) {
        ret = 0;  /* 已经修补过，直接返回 */
        goto end;
    }

    /* 使用nftw遍历目录，深度为20，对所有文件调用patch_file_ftw */
    if (nftw(dirpath, patch_file_ftw, 20, FTW_PHYS) < 0) {
        E("nftw(): %s", dirpath);
        goto end;
    }

    /* 设置修补完成标记 */
    if (set_patched(dirpath) < 0) {
        goto end;
    }

    ret = 0;

end:
    return ret;
}


/* 修补CLI函数 - 修补VS Code命令行工具
 * 参数:
 *   cli_path: CLI工具路径
 * 返回值: 成功返回0，失败返回-1
 */
static int patch_cli(char *cli_path)
{
    struct stat sb;
    int ret = -1;

    /* 检查是否已经修补过 */
    if (check_patched(cli_path) == 0) {
        ret = 0;  /* 已经修补过，直接返回 */
        goto end;
    }

    /* 获取文件状态信息 */
    if (stat(cli_path, &sb) < 0) {
        E("stat(): %s", cli_path);
        goto end;
    }

    /* 修补CLI文件 */
    if (patch_file(cli_path, &sb) < 0) {
        goto end;
    }

    /* 设置修补完成标记 */
    if (set_patched(cli_path) < 0) {
        goto end;
    }

    ret = 0;

end:
    return ret;
}


/* 修补扩展函数 - 根据extensions.json文件修补所有扩展
 * 参数:
 *   extjson_path: 扩展JSON配置文件路径
 * 返回值: 成功返回0，失败返回-1
 */
static int patch_extensions(char *extjson_path)
{
    int ret = -1, fd = -1, n_ext, i;
    struct stat sb;
    char *json_buff = NULL;
    struct fjson_object *parsed_json = NULL;

    /* 确保扩展目录存在 */
    if (stat(extdir_path, &sb) < 0 &&
            mkdir(extdir_path, S_IRWXU | S_IRWXG | S_IRWXO) < 0) {
        E("mkdir(): %s", extdir_path);
        goto end;
    }

    /* 打开扩展JSON文件 */
    if ((fd = open(extjson_path, O_CREAT | O_RDONLY,
                   S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)) < 0) {
        E("open(): %s", extjson_path);
        goto end;
    }

    /* 获取文件状态 */
    if (fstat(fd, &sb) == -1) {
        E("fstat(): %s", extjson_path);
        goto end;
    }

    /* 跳过空文件 */
    if (!sb.st_size) {
        ret = 0;
        goto end;
    }

    /* 内存映射JSON文件 */
    if ((json_buff = mmap(NULL, sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0))
            == MAP_FAILED) {
        E("mmap(): %s", extjson_path);
        goto end;
    }

    /* 解析JSON */
    if (!(parsed_json = fjson_tokener_parse(json_buff))) {
        E("fjson_tokener_parse(): invalid JSON");
        goto end;
    }

    /* 获取扩展数量 */
    n_ext = fjson_object_array_length(parsed_json);

    /* 遍历所有扩展 */
    for (i = 0; i < n_ext; i++) {
        const char *dirpath;
        struct fjson_object *extension, *location, *path;

        /* 获取扩展对象 */
        if (!(extension = fjson_object_array_get_idx(parsed_json, i))) {
            continue;
        }

        /* 获取location对象 */
        if (!fjson_object_object_get_ex(extension, "location", &location)) {
            continue;
        }

        /* 获取path对象 */
        if (!fjson_object_object_get_ex(location, "path", &path)) {
            continue;
        }

        /* 获取扩展路径 */
        if (!(dirpath = fjson_object_get_string(path))) {
            continue;
        }
        
        /* 修补扩展目录 */
        patch_dir(dirpath);
    }

    ret = 0;

end:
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


/* 创建跳过检查标记文件函数 - 创建临时文件跳过VS Code服务器要求检查
 * 这个文件的存在会让VS Code跳过某些服务器要求检查
 * 返回值: 成功返回0，失败返回-1
 */
static int create_skip_check_file(void)
{
    static const char *path = "/tmp/vscode-skip-server-requirements-check";
    int ret = -1, fd = -1;

    /* 创建标记文件，如果已存在则打开 */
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


/* 监控循环函数 - 监控扩展配置文件的变化
 * 使用epoll和inotify监控extensions.json文件的变化
 * 参数:
 *   pipe_fd: 管道文件描述符，用于接收父进程退出信号
 * 返回值: 成功返回0，失败返回-1
 */
static int monitor_loop(int pipe_fd)
{
    struct epoll_event epoll_ev = {0};
    int ret = -1, epoll_fd = -1, inotify_fd = -1, inotify_wd = -1;

    /* 创建epoll实例 */
    if ((epoll_fd = epoll_create1(0)) < 0) {
        E("epoll_create1()");
        goto end;
    }

    /* 创建inotify实例 */
    if ((inotify_fd = inotify_init()) < 0) {
        E("inotify_init()");
        goto end;
    }

    /* 添加对extensions.json文件的监控，关注写入关闭事件 */
    if ((inotify_wd = inotify_add_watch(inotify_fd, extjson_path,
                                        IN_CLOSE_WRITE)) < 0) {
        E("inotify_add_watch()");
        goto end;
    }

    /* 设置inotify事件监听 */
    epoll_ev.events = EPOLLIN | EPOLLHUP | EPOLLERR;
    epoll_ev.data.fd = inotify_fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, inotify_fd, &epoll_ev) == -1) {
        E("epoll_ctl()");
        goto end;
    }

    /* 设置管道事件监听，只关注挂起和错误 */
    epoll_ev.events = EPOLLHUP | EPOLLERR;
    epoll_ev.data.fd = pipe_fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, pipe_fd, &epoll_ev) == -1) {
        E("epoll_ctl()");
        goto end;
    }

    /* 主循环 */
    for (;;) {
        struct epoll_event events[2];
        char buf[INOBUFLEN];
        int i, nfds;

        /* 等待事件发生 */
        if ((nfds = epoll_wait(epoll_fd, events, 2, -1)) < 0) {
            E("epoll_wait()");
            goto end;
        }

        /* 处理所有事件 */
        for (i = 0; i < nfds; i++) {
            /* 检查父进程是否退出 */
            if (events[i].data.fd == pipe_fd && events[0].events & EPOLLHUP) {
                ret = 0;  /* 父进程退出，正常结束 */
                goto end;
            }

            /* 检查是否有错误 */
            if (events[0].events & EPOLLHUP || events[0].events & EPOLLERR) {
                E("epoll()");
                goto end;
            }

            /* 检查extensions.json是否有变化 */
            if (events[i].data.fd == inotify_fd &&
                events[0].events & EPOLLIN) {
                read(inotify_fd, buf, INOBUFLEN);  /* 读取事件数据 */
                sleep(5);  /* 等待文件写入完成 */
                patch_extensions(extjson_path);  /* 重新修补扩展 */
            }
        }
    }

end:
    /* 清理资源 */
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


/* 立即修补函数 - 一次性完成所有修补工作并测试
 * 修补CLI、服务器目录、扩展，然后运行VS Code版本检查
 * 返回值: 成功返回EXIT_SUCCESS，失败返回EXIT_FAILURE
 */
static int patch_now(void)
{
    pid_t child;
    int status, exitcode;
    char *argv[] = {realcli_path, "--version", 0};  /* VS Code版本检查参数 */

    /* 修补CLI工具 */
    if (patch_cli(realcli_path) < 0) {
        return EXIT_FAILURE;
    }

    /* 修补服务器目录 */
    if (patch_dir(serverdir_path) < 0) {
        return EXIT_FAILURE;
    }

    /* 修补扩展 */
    if (patch_extensions(extjson_path) < 0) {
        return EXIT_FAILURE;
    }

    /* 创建跳过检查标记文件 */
    if (create_skip_check_file() < 0) {
        return EXIT_FAILURE;
    }

    /* 创建子进程运行VS Code版本检查 */
    child = fork();
    if (child < 0) {
        E("fork()");
        return EXIT_FAILURE;
    } else if (child == 0) {
        /* 子进程执行VS Code版本检查 */
        execv(realcli_path, argv);
        E("execv(): %s", realcli_path);
        _exit(EXIT_FAILURE);
    }

    /* 等待子进程完成 */
    if (waitpid(child, &status, 0) < 0) {
        E("waitpid()");
        return EXIT_FAILURE;
    }

    /* 检查子进程退出状态 */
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
    E("Success");  /* 记录成功信息 */
    return EXIT_SUCCESS;
}


/* 主函数 - VS Code修补器入口
 * 功能:
 * 1. 设置各种路径
 * 2. 如果指定--patch-now则立即修补并退出
 * 3. 否则启动监控模式，修补后执行VS Code
 * 参数:
 *   argc: 参数数量
 *   argv: 参数数组
 * 返回值: 成功返回EXIT_SUCCESS，失败返回EXIT_FAILURE
 */
int main(int argc, char **argv)
{
    int i;
    int pipefd[2];
    pid_t child;

    /* 初始化所有路径 */
    if (setup_paths()) {
        return EXIT_FAILURE;
    }

    /* 检查是否指定了立即修补模式 */
    if (argc == 2 && strcmp(argv[1], "--patch-now") == 0) {
        opt_patch_now = 1;
        return patch_now();  /* 立即修补并退出 */
    }

    /* 设置日志文件 */
    if (setup_logfp()) {
        return EXIT_FAILURE;
    }

    /* 记录命令行参数 */
    for (i = 0; i < argc; i++) {
        errno = 0;
        E("ARG[%d] = %s", i, argv[i]);
    }

    /* 修补CLI工具 */
    if (patch_cli(realcli_path) < 0) {
        return EXIT_FAILURE;
    }

    /* 修补服务器目录 */
    if (patch_dir(serverdir_path) < 0) {
        return EXIT_FAILURE;
    }

    /* 修补扩展 */
    if (patch_extensions(extjson_path) < 0) {
        return EXIT_FAILURE;
    }

    /* 创建跳过检查标记文件 */
    if (create_skip_check_file() < 0) {
        return EXIT_FAILURE;
    }

    /* 创建管道用于父子进程通信 */
    if (pipe(pipefd) == -1) {
        E("pipe()");
        return EXIT_FAILURE;
    }

    /* 创建子进程 */
    child = fork();

    if (child < 0) {
        E("fork()");
        return EXIT_FAILURE;
    } else if (child == 0) {
        /* 子进程: 关闭写端，进入监控循环 */
        close(pipefd[1]);
        return monitor_loop(pipefd[0]);
    }

    /* 父进程: 关闭读端，执行VS Code */
    close(pipefd[0]);
    execv(realcli_path, argv);  /* 执行真正的VS Code */
    E("execv(): %s", realcli_path);
    _exit(EXIT_FAILURE);  /* 如果execv失败则退出 */
}
