/*
 * KTR2-Q10-OneClick-Flash.exe
 * Zero-dependency native Windows x64 one-click flasher for KT-R2 / Q10 (MT6878, 6+128 Wi-Fi)
 *
 * Strictly flashes ONLY 3 partitions via SP Flash Tool V6 CLI (Download Only):
 *   - boot_a      (64 MiB)
 *   - init_boot_a (8 MiB)
 *   - userdata    (3.00 GiB Android sparse -> 16 GiB ext4 Linux rootfs)
 *
 * NEVER formats flash, NEVER touches preloader, GPT, nvram, proinfo, super, vendor, or slot B.
 *
 * Build (Linux/WSL with mingw-w64):
 *   x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -municode -static \
 *       ktr2_oneclick_flash.c -o KTR2-Q10-OneClick-Flash.exe -lbcrypt -lshell32 -ladvapi32
 */

#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <bcrypt.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>

#define PROFILE_NAME       "linux-steam-q10-6g128-3part-20261206"
#define BOOT_IMG_NAME      L"boot_a_q10_6g128_linux_20261206.img"
#define INIT_BOOT_IMG_NAME L"init_boot_a_q10_6g128_linux_20261206.img"
#define USERDATA_IMG_NAME  L"userdata_q10_6g128_linux_20261206.simg"
#define SCATTER_NAME       L"MT6878-6g128-linux-steam-3part-20261206-scatter.xml"

#define BOOT_EXPECTED_SIZE      ((uint64_t)67108864ULL)
#define INIT_BOOT_EXPECTED_SIZE ((uint64_t)8388608ULL)
#define USERDATA_EXPECTED_SIZE  ((uint64_t)3218613484ULL)

#define BOOT_EXPECTED_SHA256      "2dc36dd56c50ef2746a4520cec2dd34f9e3c48576b058c251e3172cccc2c73d8"
#define INIT_BOOT_EXPECTED_SHA256 "ad324db20e5c6a2103245b39583fb509050783b3d058fa64c1ef75eaa6bc8d5c"
#define USERDATA_EXPECTED_SHA256  "73e1e5f68c20c226d51b8db1adecd217afd0abf2e46388e470843b2080baf219"

static void enable_vt_console(void) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(hOut, &mode)) {
            SetConsoleMode(hOut, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
    SetConsoleTitleW(L"KT-R2 / Q10 Linux Steam One-Click Flasher (2026-12-06)");
}

static bool has_non_ascii(const wchar_t *s) {
    while (*s) {
        if ((unsigned int)*s > 0x7Fu) return true;
        s++;
    }
    return false;
}

static void wide_to_utf8(const wchar_t *w, char *out, int out_sz) {
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, out_sz, NULL, NULL);
}

static bool get_file_size_u64(const wchar_t *path, uint64_t *size_out) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return false;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    ULARGE_INTEGER li;
    li.HighPart = fad.nFileSizeHigh;
    li.LowPart = fad.nFileSizeLow;
    *size_out = li.QuadPart;
    return true;
}

static bool is_process_running(const wchar_t *exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static bool compute_sha256(const wchar_t *path, char hex_out[65], const char *label) {
    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER total_size;
    if (!GetFileSizeEx(hFile, &total_size)) {
        CloseHandle(hFile);
        return false;
    }

    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    DWORD cbHashObj = 0, cbData = 0, cbHash = 0;
    unsigned char *pbHashObj = NULL;
    unsigned char hash[32];
    unsigned char *buf = (unsigned char *)malloc(4 * 1024 * 1024);
    bool ok = false;

    if (!buf) goto cleanup;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) goto cleanup;
    if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&cbHashObj, sizeof(DWORD), &cbData, 0) != 0) goto cleanup;
    if (BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, (PUCHAR)&cbHash, sizeof(DWORD), &cbData, 0) != 0 || cbHash != 32) goto cleanup;
    pbHashObj = (unsigned char *)malloc(cbHashObj);
    if (!pbHashObj) goto cleanup;
    if (BCryptCreateHash(hAlg, &hHash, pbHashObj, cbHashObj, NULL, 0, 0) != 0) goto cleanup;

    uint64_t done = 0;
    int last_pct = -1;
    DWORD nread = 0;
    while (ReadFile(hFile, buf, 4 * 1024 * 1024, &nread, NULL) && nread > 0) {
        if (BCryptHashData(hHash, buf, nread, 0) != 0) goto cleanup;
        done += nread;
        if (total_size.QuadPart > 0) {
            int pct = (int)((done * 100ULL) / (uint64_t)total_size.QuadPart);
            if (pct != last_pct) {
                printf("\r  [校验中] %-14s %3d%% (%llu / %llu MB)",
                       label, pct,
                       (unsigned long long)(done / (1024ULL * 1024ULL)),
                       (unsigned long long)((uint64_t)total_size.QuadPart / (1024ULL * 1024ULL)));
                fflush(stdout);
                last_pct = pct;
            }
        }
    }
    if (BCryptFinishHash(hHash, hash, 32, 0) != 0) goto cleanup;

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex_out[i * 2]     = hex[(hash[i] >> 4) & 0xF];
        hex_out[i * 2 + 1] = hex[hash[i] & 0xF];
    }
    hex_out[64] = '\0';
    ok = true;

cleanup:
    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    free(pbHashObj);
    free(buf);
    CloseHandle(hFile);
    return ok;
}

static void xml_escape_write(FILE *fp, const char *s) {
    for (; *s; s++) {
        if (*s == '&') fputs("&amp;", fp);
        else if (*s == '<') fputs("&lt;", fp);
        else if (*s == '>') fputs("&gt;", fp);
        else if (*s == '"') fputs("&quot;", fp);
        else fputc(*s, fp);
    }
}

static bool write_cli_xml(const wchar_t *xml_path, const wchar_t *spflash_dir, const wchar_t *log_dir) {
    wchar_t flash_xml[MAX_PATH], boot_p[MAX_PATH], init_p[MAX_PATH], user_p[MAX_PATH];
    swprintf(flash_xml, MAX_PATH, L"%ls\\download_agent\\flash.xml", spflash_dir);
    swprintf(boot_p,    MAX_PATH, L"%ls\\%ls", spflash_dir, BOOT_IMG_NAME);
    swprintf(init_p,    MAX_PATH, L"%ls\\%ls", spflash_dir, INIT_BOOT_IMG_NAME);
    swprintf(user_p,    MAX_PATH, L"%ls\\%ls", spflash_dir, USERDATA_IMG_NAME);

    char u_flash_xml[MAX_PATH * 3], u_log_dir[MAX_PATH * 3];
    char u_boot[MAX_PATH * 3], u_init[MAX_PATH * 3], u_user[MAX_PATH * 3];
    wide_to_utf8(flash_xml, u_flash_xml, sizeof(u_flash_xml));
    wide_to_utf8(log_dir,   u_log_dir,   sizeof(u_log_dir));
    wide_to_utf8(boot_p,    u_boot,      sizeof(u_boot));
    wide_to_utf8(init_p,    u_init,      sizeof(u_init));
    wide_to_utf8(user_p,    u_user,      sizeof(u_user));

    FILE *fp = _wfopen(xml_path, L"wb");
    if (!fp) return false;

    fputs("<?xml version='1.0' encoding='utf-8'?>\r\n"
          "<cflashtool-config version=\"1.0\">\r\n"
          "  <general>\r\n"
          "    <connect-args baud_rate=\"115200\" timeout_ms=\"600000\" com_port_name=\"\" com_port_type=\"USB-PCIE\" version=\"1.0\" conn_stage=\"2nd DA\">\r\n"
          "      <flash-xml>", fp);
    xml_escape_write(fp, u_flash_xml);
    fputs("</flash-xml>\r\n"
          "      <auth-file></auth-file>\r\n"
          "      <cert-file></cert-file>\r\n"
          "    </connect-args>\r\n"
          "    <runtime-parameter checksum_level=\"1\" log_channel=\"UART\" system_os=\"WINDOWS\" da_log_level=\"INFO\" battery_status=\"1\" version=\"1.0\" initialize_dram=\"YES\"/>\r\n"
          "    <log-info clean_hours=\"720\" log_path=\"", fp);
    xml_escape_write(fp, u_log_dir);
    fputs("\" version=\"1.0\"/>\r\n"
          "  </general>\r\n"
          "  <commands>\r\n"
          "    <WRITE-PARTITIONS version=\"1.0\">\r\n"
          "      <source-file version=\"1.0\" file_type=\"LOCAL_FILE\" file_name=\"", fp);
    xml_escape_write(fp, u_flash_xml);
    fputs("\"/>\r\n"
          "      <flash_list>\r\n"
          "        <pt name=\"boot_a\">", fp);
    xml_escape_write(fp, u_boot);
    fputs("</pt>\r\n"
          "        <pt name=\"init_boot_a\">", fp);
    xml_escape_write(fp, u_init);
    fputs("</pt>\r\n"
          "        <pt name=\"userdata\">", fp);
    xml_escape_write(fp, u_user);
    fputs("</pt>\r\n"
          "      </flash_list>\r\n"
          "    </WRITE-PARTITIONS>\r\n"
          "  </commands>\r\n"
          "</cflashtool-config>\r\n", fp);

    fclose(fp);
    return true;
}

static bool check_all_files(const wchar_t *spflash_dir) {
    struct {
        const wchar_t *rel;
        const char *label;
        uint64_t expected_size;
    } items[] = {
        { L"SPFlashToolV6.exe", "SPFlashToolV6.exe", 0 },
        { L"download_agent\\DA_BR.bin", "DA_BR.bin", 0 },
        { L"download_agent\\flash.xml", "download_agent\\flash.xml", 0 },
        { SCATTER_NAME, "3-part scatter XML", 0 },
        { BOOT_IMG_NAME, "boot_a (64 MiB)", BOOT_EXPECTED_SIZE },
        { INIT_BOOT_IMG_NAME, "init_boot_a (8 MiB)", INIT_BOOT_EXPECTED_SIZE },
        { USERDATA_IMG_NAME, "userdata (3.00 GiB)", USERDATA_EXPECTED_SIZE },
    };

    bool ok = true;
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        wchar_t full[MAX_PATH];
        swprintf(full, MAX_PATH, L"%ls\\%ls", spflash_dir, items[i].rel);
        uint64_t sz = 0;
        if (!get_file_size_u64(full, &sz)) {
            printf("\x1b[31m  [缺失] %s\x1b[0m\n", items[i].label);
            ok = false;
        } else if (items[i].expected_size != 0 && sz != items[i].expected_size) {
            printf("\x1b[31m  [大小异常] %s: 实际 %llu 字节，期望 %llu 字节\x1b[0m\n",
                   items[i].label,
                   (unsigned long long)sz,
                   (unsigned long long)items[i].expected_size);
            ok = false;
        }
    }
    return ok;
}

static void verify_all_sha256(const wchar_t *spflash_dir) {
    struct {
        const wchar_t *name;
        const char *label;
        const char *expected;
    } imgs[] = {
        { BOOT_IMG_NAME,      "boot_a",      BOOT_EXPECTED_SHA256 },
        { INIT_BOOT_IMG_NAME, "init_boot_a", INIT_BOOT_EXPECTED_SHA256 },
        { USERDATA_IMG_NAME,  "userdata",    USERDATA_EXPECTED_SHA256 },
    };

    printf("\n正在校验 3 个分区镜像的 SHA-256（约需 5~15 秒）...\n");
    bool all_ok = true;
    for (int i = 0; i < 3; i++) {
        wchar_t full[MAX_PATH];
        swprintf(full, MAX_PATH, L"%ls\\%ls", spflash_dir, imgs[i].name);
        char got[65] = {0};
        if (!compute_sha256(full, got, imgs[i].label)) {
            printf("\n\x1b[31m  [错误] 无法读取 %s\x1b[0m\n", imgs[i].label);
            all_ok = false;
            continue;
        }
        if (_stricmp(got, imgs[i].expected) == 0) {
            printf("\r\x1b[32m  [通过] %-12s SHA-256 匹配 (%s)\x1b[0m          \n", imgs[i].label, got);
        } else {
            printf("\r\x1b[31m  [失败] %-12s SHA-256 不匹配!\x1b[0m\n    实际: %s\n    期望: %s\n",
                   imgs[i].label, got, imgs[i].expected);
            all_ok = false;
        }
    }
    if (all_ok) {
        printf("\n\x1b[32m全部 3 个镜像校验通过，文件完好无损！\x1b[0m\n");
    } else {
        printf("\n\x1b[31m存在镜像损坏，请重新解压或重新下载刷机包，切勿刷入！\x1b[0m\n");
    }
}

static void run_oneclick_flash(const wchar_t *base_dir, const wchar_t *spflash_dir) {
    if (is_process_running(L"SPFlashToolV6.exe")) {
        printf("\n\x1b[31m[错误] 检测到已有 SPFlashToolV6.exe 正在运行！请先关闭后再试。\x1b[0m\n");
        return;
    }

    printf("\n====================================================================\n");
    printf("  安全刷机确认 (KT-R2 / Q10 6+128 Wi-Fi 版, MT6878 UFS)\n");
    printf("====================================================================\n");
    printf("  本次仅写入 3 个分区 (Download Only)：\n");
    printf("    1. boot_a      (64 MiB)  - Linux 启动内核\n");
    printf("    2. init_boot_a (8 MiB)   - BusyBox 通用引导 + 功放固件\n");
    printf("    3. userdata    (3.00 GiB)- Linux SteamOS 系统根分区 (会清空原 Android 数据)\n");
    printf("  安全保护：绝不格式化，绝不触碰 preloader / GPT / nvram / proinfo / super / B 槽。\n");
    printf("  日后可随时通过原厂 3 分区无损切回 Android。\n");
    printf("====================================================================\n\n");

    printf("请按以下顺序操作：\n");
    printf("  步骤 1：先【拔掉】Q10 的 USB 数据线，并将 Q10 彻底关机（黑屏状态）。\n");
    printf("  步骤 2：确认无误后，按【回车键 (Enter)】启动刷机工具等待接入...\n");
    printf("          （输入 q 后回车可取消返回）> ");
    fflush(stdout);

    char line[64] = {0};
    if (!fgets(line, sizeof(line), stdin)) return;
    if (line[0] == 'q' || line[0] == 'Q') {
        printf("已取消。\n");
        return;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t logs_root[MAX_PATH], log_dir[MAX_PATH], xml_path[MAX_PATH];
    swprintf(logs_root, MAX_PATH, L"%ls\\logs", base_dir);
    CreateDirectoryW(logs_root, NULL);
    swprintf(log_dir, MAX_PATH, L"%ls\\flash-%04d%02d%02d-%02d%02d%02d",
             logs_root, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    CreateDirectoryW(log_dir, NULL);

    swprintf(xml_path, MAX_PATH, L"%ls\\auto-write-linux-6g128-3part.xml", spflash_dir);
    if (!write_cli_xml(xml_path, spflash_dir, log_dir)) {
        printf("\x1b[31m[错误] 无法写入临时配置文件 auto-write-linux-6g128-3part.xml\x1b[0m\n");
        return;
    }

    wchar_t stdout_log[MAX_PATH];
    swprintf(stdout_log, MAX_PATH, L"%ls\\stdout.log", log_dir);
    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    HANDLE hOut = CreateFileW(stdout_log, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    wchar_t exe_path[MAX_PATH], cmdline[MAX_PATH * 3];
    swprintf(exe_path, MAX_PATH, L"%ls\\SPFlashToolV6.exe", spflash_dir);
    swprintf(cmdline, MAX_PATH * 3, L"\"%ls\" -i \"%ls\"", exe_path, xml_path);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hOut;
    si.hStdError  = hOut;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);

    printf("\n正在启动 SP Flash Tool V6 后台写入引擎...\n");
    if (!CreateProcessW(exe_path, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                        NULL, spflash_dir, &si, &pi)) {
        DWORD err = GetLastError();
        printf("\x1b[31m[错误] 无法启动 SPFlashToolV6.exe (Win32 error=%lu)\x1b[0m\n", (unsigned long)err);
        if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
        return;
    }
    if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);

    wchar_t qt_log[MAX_PATH];
    swprintf(qt_log, MAX_PATH, L"%ls\\QT_FLASH_TOOL_V6.log", log_dir);

    bool prompted_plug = false;
    bool saw_connected = false;
    bool saw_da = false;
    bool saw_boot = false;
    bool saw_init_boot = false;
    bool saw_userdata = false;
    bool saw_success = false;
    long last_pos = 0;
    long last_stdout_pos = 0;

    while (true) {
        DWORD wait_rc = WaitForSingleObject(pi.hProcess, 250);

        FILE *fp = _wfopen(qt_log, L"rb");
        if (fp) {
            fseek(fp, last_pos, SEEK_SET);
            char buf[2048];
            while (fgets(buf, sizeof(buf), fp)) {
                if (!prompted_plug && strstr(buf, "scan device START")) {
                    prompted_plug = true;
                    printf("\n\x1b[1;32m====================================================================\n");
                    printf("  [工具已就绪，正在扫描设备]\n");
                    printf("  请现在将【彻底关机/黑屏状态】的 Q10 用 USB-C 数据线插入电脑！\n");
                    printf("  （若 10 秒内无反应，请拔线后按住 音量+ 或 音量- 再插入 USB）\n");
                    printf("====================================================================\x1b[0m\n\n");
                    fflush(stdout);
                }
                if (!saw_connected && strstr(buf, "scan device succeed")) {
                    saw_connected = true;
                    printf("\x1b[32m  [1/5] 已检测到联发科 MT6878 设备连接，正在握手下载引导 (DA)...\x1b[0m\n");
                    fflush(stdout);
                }
                if (!saw_da && (strstr(buf, "2nd DA") && strstr(buf, "succeed"))) {
                    saw_da = true;
                    printf("\x1b[32m  [2/5] DA 握手成功，准备写入 3 个分区（请勿拔线！）...\x1b[0m\n");
                    fflush(stdout);
                }
                if (!saw_boot && strstr(buf, "boot_a_q10_6g128_linux_20261206.img")) {
                    saw_boot = true;
                    printf("  [3/5] 正在写入 boot_a (64 MiB)...\n");
                    fflush(stdout);
                }
                if (!saw_init_boot && strstr(buf, "init_boot_a_q10_6g128_linux_20261206.img")) {
                    saw_init_boot = true;
                    printf("  [4/5] 正在写入 init_boot_a (8 MiB)...\n");
                    fflush(stdout);
                }
                if (!saw_userdata && strstr(buf, "userdata_q10_6g128_linux_20261206.simg")) {
                    saw_userdata = true;
                    printf("  [5/5] 正在写入 userdata (3.00 GiB，约需 1~2 分钟，请耐心等待勿拔线)...\n");
                    fflush(stdout);
                }
                if (strstr(buf, "CMD:WRITE-PARTITIONS command execute successed") ||
                    strstr(buf, "CMD:WRITE-FLASH command execute successed")) {
                    saw_success = true;
                }
            }
            last_pos = ftell(fp);
            fclose(fp);
        }

        /* Also mirror live stdout progress lines if any */
        FILE *sfp = _wfopen(stdout_log, L"rb");
        if (sfp) {
            fseek(sfp, last_stdout_pos, SEEK_SET);
            char sbuf[1024];
            while (fgets(sbuf, sizeof(sbuf), sfp)) {
                size_t len = strlen(sbuf);
                while (len > 0 && (sbuf[len - 1] == '\r' || sbuf[len - 1] == '\n')) sbuf[--len] = '\0';
                if (len > 0) {
                    printf("  [SPFlash] %s\n", sbuf);
                    fflush(stdout);
                }
            }
            last_stdout_pos = ftell(sfp);
            fclose(sfp);
        }

        if (wait_rc == WAIT_OBJECT_0) break;
    }

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    /* Final log scan */
    FILE *fp = _wfopen(qt_log, L"rb");
    if (fp) {
        char buf[2048];
        while (fgets(buf, sizeof(buf), fp)) {
            if (strstr(buf, "CMD:WRITE-PARTITIONS command execute successed") ||
                strstr(buf, "CMD:WRITE-FLASH command execute successed")) {
                saw_success = true;
            }
        }
        fclose(fp);
    }

    char u_log[MAX_PATH * 3];
    wide_to_utf8(log_dir, u_log, sizeof(u_log));

    if (saw_success && exit_code == 0) {
        printf("\n\x1b[1;32m====================================================================\n");
        printf("  刷入成功！全部 3 个分区 (boot_a / init_boot_a / userdata) 写入完成！\n");
        printf("====================================================================\x1b[0m\n");
        printf("  下一步：\n");
        printf("    1. 拔掉 USB 数据线。\n");
        printf("    2. 长按电源键开机进入 Linux Steam。\n");
        printf("    3. 首次开机需约 60~90 秒自动初始化尾部 ~93 GiB 游戏分区并解压 Steam，\n");
        printf("       请耐心等待进入 Steam 登录界面，期间请勿强制断电。\n");
        printf("  日志位置: %s\n\n", u_log);
    } else {
        printf("\n\x1b[1;31m====================================================================\n");
        printf("  刷入未完成或发生错误 (exit_code=%lu)\n", (unsigned long)exit_code);
        printf("====================================================================\x1b[0m\n");
        printf("  常见排查：\n");
        printf("    1. 若卡在等待连接：请确认已安装 MediaTek USB VCOM 驱动（菜单选 [4] 下载），\n");
        printf("       或更换电脑主板原生 USB 口 / 数据线后重试。\n");
        printf("    2. 请确认设备为 Q10 / KT-R2 6+128 Wi-Fi 版（MT6878）。\n");
        printf("    3. 详细日志请查看: %s\\QT_FLASH_TOOL_V6.log\n\n", u_log);
    }
}

int wmain(int argc, wchar_t **argv) {
    enable_vt_console();

    wchar_t exe_full[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, exe_full, MAX_PATH);
    wchar_t base_dir[MAX_PATH] = {0};
    wcscpy(base_dir, exe_full);
    wchar_t *slash = wcsrchr(base_dir, L'\\');
    if (slash) *slash = L'\0';

    /* Convert to 8.3 short path if directory contains non-ASCII so SPFlashToolV6 never fails */
    wchar_t work_base[MAX_PATH] = {0};
    wcscpy(work_base, base_dir);
    if (has_non_ascii(work_base)) {
        wchar_t short_buf[MAX_PATH] = {0};
        DWORD r = GetShortPathNameW(work_base, short_buf, MAX_PATH);
        if (r > 0 && r < MAX_PATH && !has_non_ascii(short_buf)) {
            wcscpy(work_base, short_buf);
        } else {
            printf("\x1b[33m[提示] 检测到当前目录包含中文/非 ASCII 字符，SPFlashToolV6 可能无法识别路径。\n");
            printf("       建议将整个文件夹移动到纯英文路径（例如 D:\\KTR2-Flash）后再运行！\x1b[0m\n\n");
        }
    }

    wchar_t spflash_dir[MAX_PATH];
    swprintf(spflash_dir, MAX_PATH, L"%ls\\spflash", work_base);

    /* Non-interactive self-test mode: --check or --verify */
    if (argc >= 2 && _wcsicmp(argv[1], L"--check") == 0) {
        printf("KTR2-Q10-OneClick-Flash (%s) --check\n", PROFILE_NAME);
        bool ok = check_all_files(spflash_dir);
        printf("%s\n", ok ? "ALL_FILES_OK" : "MISSING_OR_BAD_FILES");
        return ok ? 0 : 1;
    }
    if (argc >= 2 && _wcsicmp(argv[1], L"--verify") == 0) {
        if (!check_all_files(spflash_dir)) return 1;
        verify_all_sha256(spflash_dir);
        return 0;
    }

    while (true) {
        printf("\x1b[1;36m====================================================================\n");
        printf("   KT-R2 / Q10 Linux Steam 一键刷机工具 (零依赖绿色版)\n");
        printf("   Profile: %s\n", PROFILE_NAME);
        printf("   适用机型: KT-R2 / Q10 6+128 Wi-Fi 版 (MT6878 / 73 UFS 分区)\n");
        printf("====================================================================\x1b[0m\n");

        if (!check_all_files(spflash_dir)) {
            printf("\n\x1b[31m[错误] 刷机包文件不完整！请确认已将全部压缩包/分卷完整解压到同一目录。\x1b[0m\n");
            printf("按回车键退出...");
            getchar();
            return 1;
        }
        printf("\x1b[32m  [就绪] 已检测到 SPFlashToolV6 与全部 3 个分区镜像。\x1b[0m\n\n");

        printf("  [1] 一键刷入 Linux Steam（推荐，全自动安全写入 3 分区）\n");
        printf("  [2] 打开 SP Flash Tool V6 图形界面（手动检查后点击 Download）\n");
        printf("  [3] 校验 3 个镜像文件 SHA-256 完整性\n");
        printf("  [4] 获取联发科 MediaTek USB VCOM 驱动（若电脑无法识别设备）\n");
        printf("  [0] 退出\n\n");
        printf("请输入选项编号并回车 [1/2/3/4/0]: ");
        fflush(stdout);

        char choice[32] = {0};
        if (!fgets(choice, sizeof(choice), stdin)) break;

        if (choice[0] == '1') {
            run_oneclick_flash(work_base, spflash_dir);
        } else if (choice[0] == '2') {
            if (is_process_running(L"SPFlashToolV6.exe")) {
                printf("\n\x1b[33mSPFlashToolV6.exe 已在运行。\x1b[0m\n");
            } else {
                wchar_t gui_exe[MAX_PATH];
                swprintf(gui_exe, MAX_PATH, L"%ls\\SPFlashToolV6.exe", spflash_dir);
                printf("\n正在打开 SPFlashToolV6 图形界面...\n");
                printf("提示：Download-XML 请选择 spflash\\download_agent\\flash.xml，\n");
                printf("      确认模式为 Download Only 且仅勾选 boot_a / init_boot_a / userdata。\n\n");
                ShellExecuteW(NULL, L"open", gui_exe, NULL, spflash_dir, SW_SHOWNORMAL);
            }
        } else if (choice[0] == '3') {
            verify_all_sha256(spflash_dir);
        } else if (choice[0] == '4') {
            printf("\n大多数 Windows 10/11 已内置通用 USB 串口驱动 (usbser.sys) 无需额外安装。\n");
            printf("如果设备管理器出现黄色感叹号 / 无法识别，正在为您打开官方驱动下载页:\n");
            printf("  https://mtkdriver.com/latest\n\n");
            ShellExecuteW(NULL, L"open", L"https://mtkdriver.com/latest", NULL, NULL, SW_SHOWNORMAL);
        } else if (choice[0] == '0') {
            break;
        } else {
            printf("\n无效选项，请重新输入。\n");
        }
        printf("\n按回车键返回主菜单...");
        fflush(stdout);
        fgets(choice, sizeof(choice), stdin);
    }
    return 0;
}
