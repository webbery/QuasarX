#include "Util/system.h"
#include "Bridge/CTP/CTPSymbol.h"
#include "Util/string_algorithm.h"
#include "nng/nng.h"
#include "nng/protocol/pubsub0/sub.h"
#include "nng/protocol/pubsub0/pub.h"
#include "nng/protocol/pipeline0/pull.h"
#include "nng/protocol/pipeline0/push.h"
#include "Bridge/ETFOptionSymbol.h"
#include "Bridge/OptionSymbolMacros.h"
#include "std_header.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
#ifdef WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "Ws2_32.lib") // 链接Winsock库
#pragma comment(lib, "iphlpapi.lib")
#else
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <ifaddrs.h>
#include <pthread.h>
#include <sys/wait.h>
#include <cerrno>
#include <sys/ioctl.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <dirent.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#endif
#include <vector>
#include <fstream>
#include <algorithm>
#include <chrono>
#include "Util/string_algorithm.h"
#include "server.h"

#ifdef HAVE_CUDA
#include <cuda_runtime.h>
#endif
#include <stdio.h>
#ifdef WIN32
#define popen _popen
#define pclose _pclose
#endif

// 节点配置统一格式：{"params": {"key": {"value": ...}}}。
// 这里集中实现，避免每个节点各写一份 params[key]["value"] 解析。
// 传入 params 节点本身（即 config["params"]），不是整个 config。
namespace {
    const nlohmann::json* findValue(const nlohmann::json& params, const char* key) {
        if (!params.is_object() || !params.contains(key)) {
            return nullptr;
        }
        const auto& node = params[key];
        if (node.is_object()) {
            return node.contains("value") ? &node["value"] : nullptr;
        }
        return &node;
    }
}

/// 安全取嵌套配置对象：键缺失、父级不是对象、值不是对象时返回空对象
nlohmann::json nested(const nlohmann::json& parent, const char* key) {
    if (!parent.is_object()) {
        return nlohmann::json::object();
    }
    auto it = parent.find(key);
    if (it == parent.end() || !it->is_object()) {
        return nlohmann::json::object();
    }
    return *it;
}

std::filesystem::path utf8Path(const String& utf8) {
#ifdef _WIN32
    return std::filesystem::path(utf8_to_utf16(utf8));
#else
    return std::filesystem::path(utf8);
#endif
}

std::string GetIP() {
#ifdef WIN32
  WSADATA wsaData;
  char hostname[256];
  struct addrinfo hints, *res, *ptr;
  int status, addrCount = 0;

  // 初始化Winsock
  status = WSAStartup(MAKEWORD(2, 2), &wsaData);
  if (status != 0) {
    return "";
  }

  ZeroMemory(&hints, sizeof(hints));
  hints.ai_family = AF_UNSPEC; // 不指定IP版本，IPv4或IPv6
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  // 获取本地主机名
  gethostname(hostname, sizeof(hostname));

  // 解析主机名以获取地址信息
  status = getaddrinfo(hostname, NULL, &hints, &res);
  if (status != 0) {
    WSACleanup();
    return "";
  }

  std::vector<std::string> ip4;
  // 遍历地址信息链表
  for (ptr = res; ptr != NULL; ptr = ptr->ai_next) {
    void* addrPtr = nullptr;
    if (ptr->ai_family == AF_INET) {
      struct sockaddr_in* ipv4 = reinterpret_cast<struct sockaddr_in*>(ptr->ai_addr);
      addrPtr = &(ipv4->sin_addr);
    }
    else {
      continue;
      //struct sockaddr_in6* ipv6 = reinterpret_cast<struct sockaddr_in6*>(ptr->ai_addr);
      //addrPtr = &(ipv6->sin6_addr);
    }

    // 打印IP地址
    char ipstr[INET6_ADDRSTRLEN];
    inet_ntop(ptr->ai_family, addrPtr, ipstr, sizeof(ipstr));

    std::vector<std::string> tokens;
    split(ipstr, tokens, ".");
    if (tokens.size() == 4 && tokens[3] == "1")
      continue;
    ip4.push_back(ipstr);
  }

  freeaddrinfo(res); // 释放地址信息链表
  WSACleanup(); // 清理Winsock

  if (ip4.size() >= 1)
    return ip4.front();
  return "";
#else
    struct ifaddrs *ifaddr, *ifa;
    // 获取网络接口地址
    if (getifaddrs(&ifaddr) == -1) {
        return "";
    }

    std::vector<std::string> ip4;
    // 遍历所有接口
    for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        // 只处理IPv4地址
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }

        // 获取IP地址
        char host[INET_ADDRSTRLEN];
        if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, sizeof(host), nullptr, 0, NI_NUMERICHOST) == 0) {
            // std::cout << ifa->ifa_name << ": " << host << std::endl;
            std::vector<std::string> tokens;
            split((String)host, tokens, ".");
            if (tokens.size() == 4 && tokens[2] == "0" && tokens[3] == "1")
                continue;
                
            ip4.push_back(host);
        }
    }

    // 释放接口地址
    freeifaddrs(ifaddr);
    if (ip4.size() >= 1)
        return ip4.front();
    return "";
#endif
}

String GetMacAddr() {
    char mac[64];
    memset(mac, 0, 64);
#ifdef WIN32
    PIP_ADAPTER_ADDRESSES pAddresses = NULL;
    ULONG outBufLen = 0;
    DWORD dwRetVal = 0;

    // 第一次调用，获取所需缓冲区大小
    GetAdaptersAddresses(AF_UNSPEC, 0, NULL, pAddresses, &outBufLen);
    if (outBufLen == 0) {
        return "";
    }

    pAddresses = (IP_ADAPTER_ADDRESSES*)malloc(outBufLen);
    if (pAddresses == NULL) {
        return "";
    }

    dwRetVal = GetAdaptersAddresses(AF_UNSPEC, 0, NULL, pAddresses, &outBufLen);
    if (dwRetVal == NO_ERROR) {
        PIP_ADAPTER_ADDRESSES pCurr = pAddresses;
        while (pCurr) {
            // 过滤条件：非回环适配器且 MAC 地址长度为 6 字节（以太网）
            if (pCurr->IfType != IF_TYPE_SOFTWARE_LOOPBACK &&
                pCurr->PhysicalAddressLength == 6) {
                unsigned char* macAddr = pCurr->PhysicalAddress;
                snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                    macAddr[0], macAddr[1], macAddr[2],
                    macAddr[3], macAddr[4], macAddr[5]);
                printf("MAC地址: %s\n", mac);   // 可选调试输出
                break;
            }
            pCurr = pCurr->Next;
        }
}
    free(pAddresses);
#else
    int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd < 0) {
        perror("socket创建失败");
        return "";
    }

    struct if_nameindex *if_ni, *i;
    if_ni = if_nameindex();
    if (if_ni == NULL) {
        perror("if_nameindex");
        close(sockfd);
        return "";
    }

    struct ifreq ifr;
    for (i = if_ni; i->if_index != 0 && i->if_name != NULL; ++i) {
        // 跳过回环接口
        if (strcmp(i->if_name, "lo") == 0)
            continue;

        strncpy(ifr.ifr_name, i->if_name, IFNAMSIZ - 1);
        ifr.ifr_name[IFNAMSIZ - 1] = '\0';

        if (ioctl(sockfd, SIOCGIFHWADDR, &ifr) == -1) {
            // 此接口可能无 MAC 地址或权限不足，继续尝试下一个
            continue;
        }

        // 检查 MAC 地址长度（一般为 6 字节）
        if (ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER)
            continue;  // 不是以太网接口

        unsigned char* mac_addr = (unsigned char*)ifr.ifr_hwaddr.sa_data;

        // 转换为字符串
        snprintf(mac, sizeof(mac),
                 "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac_addr[0], mac_addr[1], mac_addr[2],
                 mac_addr[3], mac_addr[4], mac_addr[5]);

        break;
    }

    if_freenameindex(if_ni);
    close(sockfd);
#endif
    return mac;
}

#ifndef WIN32

/// 子进程超时上限（毫秒）
constexpr int kDefaultCommandTimeoutMs = 300000;   // 5 分钟

namespace {

/// 杀掉子进程所在的整个进程组
void KillProcessGroup(pid_t pid) {
    if (pid <= 0) return;
    kill(-pid, SIGKILL);   // 进程组（含孙进程）
    kill(pid, SIGKILL);    // 子进程本身
}

/// 等子进程结束：收管道输出 + 收割退出状态
///
/// 超时或服务退出时杀掉整个进程组。返回子进程是否正常退出（退出码 0）。
bool WaitChildWithTimeout(int pipefd, pid_t pid, String& output, int timeoutMs,
                          const String& what) {
    // 读端设为非阻塞，配合 poll 使用
    int flags = fcntl(pipefd, F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd, F_SETFL, flags | O_NONBLOCK);

    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(timeoutMs);
    std::array<char, 128> buffer;
    int status = 0;
    bool childExited = false;
    bool eof = false;

    while (true) {
        // 取走管道里现成的数据；返回 0 表示写端已关闭
        for (;;) {
            ssize_t n = read(pipefd, buffer.data(), buffer.size() - 1);
            if (n > 0) {
                output.append(buffer.data(), n);
                continue;
            }
            if (n == 0) { eof = true; break; }
            if (errno == EINTR) continue;
            break;   // EAGAIN：暂时没数据
        }

        // 子进程是否已退出
        if (!childExited) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                childExited = true;
            } else if (w < 0 && errno != EINTR) {
                break;
            }
        }

        // 数据取完且子进程已退 → 收工
        if (childExited) {
            ssize_t n = read(pipefd, buffer.data(), buffer.size() - 1);
            if (n > 0) { output.append(buffer.data(), n); continue; }
            break;
        }

        // 服务退出 → 立刻中止
        if (Server::IsExit()) {
            WARN("RunCommand: server exiting, killing child {}", what);
            KillProcessGroup(pid);
            waitpid(pid, &status, 0);
            return false;
        }

        // 墙钟超时 → 杀整个进程组
        if (std::chrono::steady_clock::now() >= deadline) {
            WARN("RunCommand: timeout after {}ms, killing process group {}",
                 timeoutMs, what);
            KillProcessGroup(pid);
            waitpid(pid, &status, 0);
            return false;
        }

        // 等管道可读（100ms 一轮）
        // 写端已关闭时 poll 会立刻返回 POLLHUP（空转），改用短睡
        if (eof) {
            usleep(100 * 1000);
        } else {
            struct pollfd pfd {};
            pfd.fd = pipefd;
            pfd.events = POLLIN;
            poll(&pfd, 1, 100);
        }
    }

    if (!childExited) {
        waitpid(pid, &status, 0);
    }
    if (WIFSIGNALED(status)) {
        WARN("RunCommand: child killed by signal {} (sig={}) {} rss={:.1f}MB",
             WTERMSIG(status), WTERMSIG(status), what, getProcessRSS());
        return false;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        WARN("RunCommand: child exit code {} {}", WEXITSTATUS(status), what);
        return false;
    }
    return true;
}

}  // namespace

#endif  // WIN32

bool RunCommand(const std::string& cmd) {
  if (system(cmd.c_str())) {
    FATAL("run command {} fail.", cmd);
    return false;
  }
  return true;
}

bool RunCommand(const std::string& cmd, String& output) {
#ifdef WIN32
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    HANDLE hStdoutRd, hStdoutWr;
    if (!CreatePipe(&hStdoutRd, &hStdoutWr, &sa, 0)) {
        WARN("RunCommand: CreatePipe failed: err={} cmd={}", GetLastError(), cmd);
        return false;
    }
    SetHandleInformation(hStdoutRd, HANDLE_FLAG_INHERIT, 0);

    PROCESS_INFORMATION pi;
    STARTUPINFOA si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hStdoutWr;
    si.hStdError = hStdoutWr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::string command = "cmd /c " + cmd;  // 使用cmd执行命令

    BOOL success = CreateProcessA(
        NULL,
        command.data(),
        NULL,
        NULL,
        TRUE,
        0,
        NULL,
        NULL,
        &si,
        &pi
    );

    if (!success) {
        DWORD err = GetLastError();
        CloseHandle(hStdoutWr);
        CloseHandle(hStdoutRd);
        WARN("RunCommand: CreateProcess failed: err={} cmd={}", err, cmd);
        return false;
    }

    CloseHandle(hStdoutWr);

    const int BUFFER_SIZE = 4096;
    char buffer[BUFFER_SIZE];
    DWORD bytesRead;
    output.clear();

    while (true) {
        BOOL readSuccess = ReadFile(hStdoutRd, buffer, BUFFER_SIZE - 1, &bytesRead, NULL);
        if (!readSuccess || bytesRead == 0) {
            break;
        }
        buffer[bytesRead] = '\0';
        output += buffer;
    }
    output = to_utf8(output);
    WaitForSingleObject(pi.hProcess, INFINITE);

    // 获取子进程退出码
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hStdoutRd);

    if (exitCode != 0) {
        WARN("RunCommand: child exit code {} cmd={}", exitCode, cmd);
    }
    return exitCode == 0;
#else
    int pipefd[2];
    if (pipe(pipefd) == -1) {
        WARN("RunCommand: pipe() failed: {} (errno={}) cmd={}", strerror(errno), errno, cmd);
        return false;
    }

    pid_t pid = fork();
    if (pid == -1) {
        WARN("RunCommand: fork() failed: {} (errno={}) cmd={} rss={:.1f}MB",
             strerror(errno), errno, cmd, getProcessRSS());
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }

    if (pid == 0) { // 子进程
        setpgid(0, 0);   // 自成组长，超时时父进程能整组杀
        close(pipefd[0]); // 关闭读端
        dup2(pipefd[1], STDOUT_FILENO); // 标准输出重定向到管道
        dup2(pipefd[1], STDERR_FILENO); // 标准错误也重定向到管道
        close(pipefd[1]);

        // 使用 /bin/sh -c 执行完整命令，支持 &&、管道等 shell 语法
        execl("/bin/sh", "sh", "-c", cmd.c_str(), nullptr);
        exit(1); // 如果 execl 失败
    } else { // 父进程
        close(pipefd[1]); // 关闭写端
        setpgid(pid, pid); // 与子进程的 setpgid 竞态时，总有一个生效

        bool ok = WaitChildWithTimeout(pipefd[0], pid, output,
                                       kDefaultCommandTimeoutMs, "cmd=" + cmd);
        close(pipefd[0]);
        return ok;
    }
#endif
  return true;
}

namespace {

#ifdef WIN32
/**
 * 把 argv 拼成 Windows 命令行（CRT 解析规则）。
 *
 * 含空格或引号的参数用双引号包起来；引号前的反斜杠成对转义。
 */
String BuildWindowsCommandLine(const Vector<String>& argv) {
    String line;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) line += ' ';
        const String& arg = argv[i];
        if (arg.empty()) {
            line += "\"\"";
            continue;
        }
        if (arg.find_first_of(" \t\"") == String::npos) {
            line += arg;
            continue;
        }
        line += '"';
        for (size_t j = 0; j < arg.size(); ++j) {
            size_t backslashes = 0;
            while (j < arg.size() && arg[j] == '\\') {
                ++backslashes;
                ++j;
            }
            if (j == arg.size()) {
                line.append(backslashes * 2, '\\');
                break;
            }
            if (arg[j] == '"') {
                line.append(backslashes * 2 + 1, '\\');
                line += '"';
            } else {
                line.append(backslashes, '\\');
                line += arg[j];
            }
        }
        line += '"';
    }
    return line;
}
#endif

}  // namespace

bool RunCommand(const Vector<String>& argv, String& output) {
    if (argv.empty()) return false;
    output.clear();
#ifdef WIN32
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    HANDLE hStdoutRd, hStdoutWr;
    if (!CreatePipe(&hStdoutRd, &hStdoutWr, &sa, 0)) {
        WARN("RunCommand: CreatePipe failed: err={}", GetLastError());
        return false;
    }
    SetHandleInformation(hStdoutRd, HANDLE_FLAG_INHERIT, 0);

    PROCESS_INFORMATION pi;
    STARTUPINFOA si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hStdoutWr;
    si.hStdError = hStdoutWr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    String command = BuildWindowsCommandLine(argv);
    std::vector<char> mutableCmd(command.begin(), command.end());
    mutableCmd.push_back('\0');

    BOOL success = CreateProcessA(
        argv[0].c_str(),
        mutableCmd.data(),
        NULL,
        NULL,
        TRUE,
        0,
        NULL,
        NULL,
        &si,
        &pi
    );

    if (!success) {
        DWORD err = GetLastError();
        CloseHandle(hStdoutWr);
        CloseHandle(hStdoutRd);
        WARN("RunCommand: CreateProcess failed: err={} program={}", err, argv[0]);
        return false;
    }

    CloseHandle(hStdoutWr);

    const int BUFFER_SIZE = 4096;
    char buffer[BUFFER_SIZE];
    DWORD bytesRead;
    while (true) {
        BOOL readSuccess = ReadFile(hStdoutRd, buffer, BUFFER_SIZE - 1, &bytesRead, NULL);
        if (!readSuccess || bytesRead == 0) break;
        buffer[bytesRead] = '\0';
        output += buffer;
    }
    output = to_utf8(output);
    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hStdoutRd);

    if (exitCode != 0) {
        WARN("RunCommand: child exit code {} program={}", exitCode, argv[0]);
    }
    return exitCode == 0;
#else
    int pipefd[2];
    if (pipe(pipefd) == -1) {
        WARN("RunCommand: pipe() failed: {} (errno={}) program={}",
             strerror(errno), errno, argv[0]);
        return false;
    }

    pid_t pid = fork();
    if (pid == -1) {
        WARN("RunCommand: fork() failed: {} (errno={}) program={}",
             strerror(errno), errno, argv[0]);
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }

    if (pid == 0) {  // 子进程
        setpgid(0, 0);   // 自成组长，超时时父进程能整组杀
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);

        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto& arg : argv) {
            cargv.push_back(const_cast<char*>(arg.c_str()));
        }
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }

    close(pipefd[1]);
    setpgid(pid, pid); // 与子进程的 setpgid 竞态时，总有一个生效

    bool ok = WaitChildWithTimeout(pipefd[0], pid, output,
                                   kDefaultCommandTimeoutMs,
                                   "program=" + argv[0]);
    close(pipefd[0]);
    return ok;
#endif
}

int MovetoLineStart(std::ifstream* fs) {
    fs->seekg(-1, std::ios_base::cur);
    for (int i = fs->tellg(); i > 0; i--) {
        if (fs->peek() == '\n') {
            fs->get();
            return i;
        }
        fs->seekg(i, std::ios_base::beg);
    }
    return -1;
}

void GetLinesReverse(std::ifstream* fs) {
    // Go to the last character before EOF
    fs->seekg(-1, std::ios_base::end);
    int pos = MovetoLineStart(fs);
    int count = 10;
    std::string lastline = "";
    while (pos > 0) {
        if (count <= 0) {
            return;
        }
        getline(*fs, lastline);
        fs->seekg(pos);
        pos = MovetoLineStart(fs);
        --count;
    }
}

std::string GetLastLine(std::ifstream* fs) {
    // Go to the last character before EOF
    fs->seekg(-1, std::ios_base::end);
    if (MovetoLineStart(fs) < 0) {
        fs->close();
        return "";
    }
    std::string lastline = "";
    std::getline(*fs, lastline);
    fs->close();
    return lastline;
}

bool Subscribe(const std::string& uri, nng_socket& sock, short tick, short hwm) {
  int rv = nng_sub0_open(&sock);
  if (rv != 0) {
    printf("ERROR: nng_sub0_open fail.\n");
    return false;
  }

  if ((rv = nng_socket_set(sock, NNG_OPT_SUB_SUBSCRIBE, "", 0)) != 0) {
    printf("ERROR: nng_socket_set_string fail: %s\n", nng_strerror(rv));
    return false;
  }

  // if ((rv == nng_setopt_size(sock, NNG_OPT_RECVBUF, hwm))) {
  //   printf("ERROR: nng_setopt_size fail: %s\n", nng_strerror(rv));
  //   return false;
  // }
  if ((rv = nng_socket_set_ms(sock, NNG_OPT_RECVTIMEO, tick)) != 0) {
    printf("ERROR: nng_socket_set_int fail: %s\n", nng_strerror(rv));
    return false;
  }
  
  rv = nng_dial(sock, uri.c_str(), nullptr, NNG_FLAG_NONBLOCK);//NNG_FLAG_NONBLOCK
  if (rv != 0) {
    printf("ERROR: nng_dial fail: %s.\n", nng_strerror(rv));
    return false;
  }
  return true;
}

bool Publish(const std::string& uri, nng_socket& sock)
{
  int rv = nng_pub0_open(&sock);
  if (rv != 0) {
    printf("ERROR: nng_pub0_open fail: %s\n", nng_strerror(rv));
    return false;
  }
  rv = nng_listen(sock, uri.c_str(), nullptr, 0);
  if (rv != 0) {
    printf("ERROR: nng_listen(%s) fail: %s\n", uri.c_str(), nng_strerror(rv));
    nng_close(sock);
    sock.id = 0;
    return false;
  }
  return true;
}

bool Puller(const String& uri, nng_socket& sock)
{
    int rv = nng_pull0_open(&sock);
    if (rv != 0) {
        printf("ERROR: nng_pull0_open fail.\n");
        return false;
    }
    rv = nng_listen(sock, uri.c_str(), NULL, 0);
    if (rv != 0) {
        printf("ERROR: nng_listen fail: %s.\n", nng_strerror(rv));
        return false;
    }
    return true;
}

bool Pusher(const String& uri, nng_socket& sock)
{
    int rv = nng_push0_open(&sock);
    if (rv != 0) {
        printf("ERROR: nng_push0_open fail.\n");
        return false;
    }
    rv = nng_dial(sock, uri.c_str(), NULL, NNG_FLAG_NONBLOCK);
    if (rv != 0) {
        printf("ERROR: nng_dial fail: %s.\n", nng_strerror(rv));
        return false;
    }
    return true;
}

bool ReadQuote(nng_socket& sock, QuoteInfo& quote, const Set<symbol_t>& filter) {
  char* buff = NULL;
  size_t sz = 0;
  int rv = nng_recv(sock, &buff, &sz, NNG_FLAG_ALLOC);
  if (rv != 0) {
      nng_free(buff, sz);
      return false;
  }
  constexpr static std::size_t flags = yas::mem | yas::binary;
  yas::shared_buffer buf;
  buf.assign(buff, sz);
  yas::load<flags>(buf, quote);
  nng_free(buff, sz);
  if (!filter.empty()) {
    if (filter.count(quote._symbol) == 0)
      return false;;
  }
  return true;
}

void SendSSE(const nng_socket& sock, const String& event, const Map<String, String>& data) {
    auto msg = format_sse(event, data);
    nng_send(sock, msg.data(), msg.size(), NNG_FLAG_NONBLOCK);
}

#ifdef _WIN32
void __cpuid(unsigned int output[4], unsigned int EAX, unsigned int ECX) {
}
unsigned int __xgetbv(unsigned int ECX) {
    return 0;
}
#else
void __cpuid (unsigned int output[4], unsigned int EAX, unsigned int ECX) {    
  unsigned int a, b, c, d;
  __asm("cpuid"  : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(EAX),"c"(ECX) : );
  output[0] = a;
  output[1] = b;
  output[2] = c;
  output[3] = d;
}

unsigned int __xgetbv (unsigned int ECX) {
  unsigned int ret = 0;
  __asm("xgetbv" : "=a"(ret) : "c"(ECX) : );
  return ret;
}
#endif

bool IsSupportCuda() {
#ifdef HAS_CUDA
#endif
  return false;
}

SIMDSupport GetSIMDSupport() {
    unsigned int CPUInfo[4] = {0}, ECX = 0, EDX = 0, XCR0_EAX = 0;
    __cpuid(CPUInfo, 1, 0);
    ECX = CPUInfo[2];
    EDX = CPUInfo[3];
 
    if(EDX & 0x00800000)
        return SIMDSupport::MMX;
    if(EDX & 0x02000000)
        return SIMDSupport::SSE;
    if(EDX & 0x04000000)
        printf("CPU Support SSE2\n");
    if(ECX & 1)
        printf("CPU Support SSE3\n");
    if(ECX & 0x00000200)
        printf("CPU Support SSSE3\n");
    if(ECX & 0x00080000)
        printf("CPU Support SSE4.1\n");
    if(ECX & 0x00100000)
        printf("CPU Support SSE4.2\n");
    if(ECX & 0x02000000)
        printf("CPU Support AES\n");
    if(ECX & 0x10000000)
        printf("CPU Support AVX\n");
    if(ECX & 0x08000000)
        printf("OS Support XSAVE\n");
    else{
        printf("OS not Support XSAVE, OS not Support SIMD\n");
        return SIMDSupport::None;
    }
 
    XCR0_EAX = __xgetbv(0);
    if(XCR0_EAX & 0x00000002)
        printf("OS Support SSE/SSE2/SSE3/SSE4\n");
    if(XCR0_EAX & 0x00000004)
        printf("OS Support AVX\n");
    if(XCR0_EAX & 0x00000040)
        printf("OS Support AVX-512\n");
    return SIMDSupport::None;
}

void SetCurrentThreadName(const char* name) {
    // Linux/macOS (使用 pthread)
#if defined(__APPLE__) || defined(__linux__)
    pthread_t this_thread = pthread_self();
    pthread_setname_np(this_thread, name);
#elif defined(_WIN32)
    // Windows 10+ 支持
    wchar_t wname[256];
    mbstowcs(wname, name, 256);
    SetThreadDescription(GetCurrentThread(), wname);
#endif
    // 其他平台可能无实现
}

namespace {
  const Map<String, char>& exchange_map() {
    static const Map<String, char> m{{"SZ", MT_Shenzhen}, {"SH", MT_Shanghai}, {"BJ", MT_Beijing}};
    return m;
  }
}

symbol_t to_symbol(const String& symbol, const String& exchange, contract_type t) {
  List<String> tokens;
  split(symbol, tokens, ".");
  String strSymbol = tokens.back();
  symbol_t id;
  memset(&id, 0, sizeof(symbol_t));
  auto code = atoi(strSymbol.c_str());
  if (exchange.empty()) {
    // 优先通过代码前缀判断资产类型（不依赖 _markets）
    ContractType ct = ContractType::AStock;
    if (code >= 510000 && code <= 539999) ct = ContractType::ETF;          // 上交所ETF: 510-539
    else if (code >= 550000 && code <= 559999) ct = ContractType::ETF;     // 上交所ETF: 550-559
    else if (code >= 560000 && code <= 569999) ct = ContractType::ETF;     // 上交所ETF: 560-569
    else if (code >= 588000 && code <= 589000) ct = ContractType::ETF;     // 科创ETF: 588/589
    else if (code >= 159000 && code <= 159999) ct = ContractType::ETF;     // 深交所ETF: 159
    else if (strSymbol.size() == 8) {   // ETF期权
        ct = ContractType::EureanOption;

    } else {
      auto fallback = Server::GetContractType(strSymbol);
      ct = fallback.first;
    }
    switch (ct) {
    case ContractType::AStock: id._type = contract_type::stock; break;
    case ContractType::ETF: id._type = contract_type::exchange_traded_fund; break;
    case ContractType::Future: id._type = contract_type::future; break;
    case ContractType::AmericanOption: {
        auto name = Server::GetName(symbol);
        ETFOptionSymbol option(symbol, name);
        return option;
    }
    case ContractType::Option: case ContractType::EureanOption: {
        // Option 需要通过 Server::GetContractType 返回的第二个参数判断 call/put
        auto optCt = Server::GetContractType(strSymbol);
        auto name = Server::GetName(symbol);
        ETFOptionSymbol option(symbol, name);
        id = option;
        id._type = contract_type::option;
        SET_SYMBOL_OPT_DIRECTION(id, optCt.second ? 1 : 0);
    }
    break;
    case ContractType::Index: id._type = contract_type::index; break;
    default: break;
    }
    // ── CFFEX 股指期权格式检测 (IO/HO/MO + YYMM + C/P + strike) ──
    // 若 _markets 未注册 (不在 option_market.csv 中), 按字符串格式兜底解析
    if (id._type == contract_type::stock && parse_cffex_option(id, strSymbol)) {
        // parse_cffex_option 已填充 _type/_year/_month/_price/_exchange
        // 继续走下面的 exchange 赋值逻辑
    }
    if (tokens.size() > 1) {
      auto excName = to_upper(tokens.front());
      auto exchangeItr = exchange_map().find(excName);
      if (exchangeItr == exchange_map().end()) {
        // 排查用：保留原来的抛出行为，但先把非法前缀打出来
        WARN("[to_symbol] unknown exchange prefix '{}' in '{}' (expected SZ/SH/BJ)", excName, symbol);
        id._exchange = exchange_map().at(excName);
      } else {
        id._exchange = exchangeItr->second;
      }
    } else {
        if (id._type == contract_type::option) {
            
        } else {
            id._exchange = Server::GetExchange(strSymbol);
        }
    }
  } else {
    id._exchange = exchange_map().at(exchange);
    id._type = t;
  }
  id._symbol = code;
  return id;
}

symbol_t to_symbol(const String& code, const ContractInfo& security) {
  switch (ConvertContractType(security._type)) {
    case ContractType::ETF:
    case ContractType::AStock:
    return to_symbol(code);
    break;
    default:
    break;
  }
  if (security._exchange == ExchangeName::MT_Shanghai || security._exchange == MT_Shenzhen) {
    return ETFOptionSymbol(code, security._name);
  }
  WARN("not support symbol: type={}", (int)security._type);
  return symbol_t();
}

symbol_t null_symbol()
{
    static symbol_t sym;
    memset(&sym, 0, sizeof(symbol_t));
    return sym;
}

String get_symbol(const symbol_t& symbol) {
  if (symbol._type == contract_type::future) {
    return CTPObjectName(symbol._opt) + std::to_string(symbol._symbol);
  }
  else if (symbol._type == contract_type::option) {
    char CP = (GET_SYMBOL_OPT_DIRECTION(symbol) ? 'C' : 'P');
    if (symbol._exchange == MT_Shenzhen || symbol._exchange == MT_Shanghai || symbol._exchange == MT_Beijing) {
        ETFOptionSymbol etfOpt(symbol);
        return etfOpt.name();
    } else {
      char buff[5] = {0};
      snprintf(buff, 5, "%02d%02d", symbol._year, symbol._month);
      return CTPObjectName(symbol._opt) + buff + CP + std::to_string(symbol._price * 100);
    }
  }
  else {
#define CHINA_STOCK_SIZE 7
    String head;
    if (symbol._exchange == MT_Shenzhen) {
      head = "sz.";
    }
    else if (symbol._exchange == MT_Shanghai) {
      head = "sh.";
    }
    else if (symbol._exchange == MT_Beijing) {
      head = "bj.";
    }
    if (!head.empty()) {
      char buff[CHINA_STOCK_SIZE] = {0};
      snprintf(buff, CHINA_STOCK_SIZE, "%06d", symbol._symbol);
      return head + String(buff, 6);
    }
    
    return format_symbol(std::to_string(symbol._symbol));
  }
  WARN("unknow symbol type: {}", (int)symbol._type);
  return std::to_string(*(int32_t*)&symbol);
}

bool operator==(const symbol_t& left, const symbol_t& right) {
  return memcmp(&left, &right, sizeof(symbol_t)) == 0;
}

bool operator<(const symbol_t& left, const symbol_t& right) {
  return memcmp(&left, &right, sizeof(symbol_t)) < 0;
}

bool is_future(symbol_t sym) {
  return sym._type == contract_type::future;
}

bool is_stock(symbol_t sym) {
  return sym._type == contract_type::stock;
}

bool is_etf_option(symbol_t symbol) {
  if (symbol._exchange == ExchangeName::MT_Shenzhen || symbol._exchange == MT_Shanghai) {
      return is_option(symbol);
  }
  return false;
}

bool is_option(symbol_t sym) {
  return sym._type == contract_type::option;
}
bool is_fund(symbol_t sym) {
  return sym._type == contract_type::fund;
}

bool is_etf(symbol_t sym) {
  return sym._type == contract_type::exchange_traded_fund;
}

bool is_null(symbol_t sym)
{
    return sym._symbol == 0;
}

Set<symbol_t> get_holds(const AccountPosition& account) {
  Set<symbol_t> holds;
  for (auto& item: account._positions) {
    holds.insert(item._symbol);
  }
  return holds;
}

MarketType getMarketType(symbol_t stock)
{
    int prefix = stock._symbol / 1000;
    switch (prefix)
    {
    case 300:   // 创业板
        return MarketType::GEMMarkget;
    case 688:   // 科创板
        return MarketType::STARMarket;
    case 400: // 新三板
    case 430:
    case 830:
        return MarketType::ThreeMarket;
    default: {
        int h = prefix / 100;
        if (h == 8 || h == 9)
            return MarketType::BJMarket;
    }
        return MarketType::AStock;
    }
}

std::string GetProgramPath() {
#ifdef WIN32
    TCHAR path[MAX_PATH] = { 0 };
    if (GetModuleFileName(NULL, path, MAX_PATH) == 0) {
        return "";
    }
    return path;
#else
    static std::string program_path;
    static std::once_flag flag;
    
    std::call_once(flag, []() {
    const std::size_t MAXBUFSIZE = 2048;
        char path[MAXBUFSIZE] = {'\0'};
        ssize_t count = readlink("/proc/self/exe", path, MAXBUFSIZE);
        if (count != -1) {
            path[count] = '\0';
            program_path = path;
        } else {
            program_path = "unknown";
        }
    });
    
    return program_path;
#endif
}

#ifdef __linux__
CPUPerformanceMesure::CPUPerformanceMesure() {
    int retval = PAPI_library_init(PAPI_VER_CURRENT);
    if (retval != PAPI_VER_CURRENT) {
        fprintf(stderr, "PAPI init error: %s\n", PAPI_strerror(retval));
        return ;
    }
    if (PAPI_create_eventset(&EventSet) != PAPI_OK) {
        fprintf(stderr, "Failed to create event set\n");
        return ;
    }
}

bool CPUPerformanceMesure::RegistEvents(const Vector<int>& events) {
  // 添加总指令数和时钟周期
  // int events[] = { PAPI_TOT_INS, PAPI_TOT_CYC };
  if (PAPI_add_events(EventSet, (int*)&(events[0]), events.size()) != PAPI_OK) {
      fprintf(stderr, "Failed to add events\n");
      return false;
  }
  return true;
}

bool CPUPerformanceMesure::Start() {
  return PAPI_start(EventSet) == PAPI_OK;
}

bool CPUPerformanceMesure::Stop(Vector<long long>& values) {
  if (PAPI_stop(EventSet, &values[0]) != PAPI_OK) {
      fprintf(stderr, "Failed to stop counting\n");
      return false;
  }
  return true;
}

CPUPerformanceMesure::~CPUPerformanceMesure() {
    PAPI_cleanup_eventset(EventSet);
    PAPI_destroy_eventset(&EventSet);
    PAPI_shutdown();
}

#endif

#ifdef __USE_CUDA__
size_t getNbBytes(nvinfer1::DataType t, int64_t vol) noexcept
{
    switch (t)
    {
    case nvinfer1::DataType::kINT64: return 8 * vol;
    case nvinfer1::DataType::kINT32:
    case nvinfer1::DataType::kFLOAT: return 4 * vol;
    case nvinfer1::DataType::kBF16:
    case nvinfer1::DataType::kHALF: return 2 * vol;
    case nvinfer1::DataType::kBOOL:
    case nvinfer1::DataType::kUINT8:
    case nvinfer1::DataType::kINT8: return vol;
    case nvinfer1::DataType::kFP8:
#if CUDA_VERSION < 11060
        assert(false && "FP8 is not supported");
#else
        return vol;
#endif
    case nvinfer1::DataType::kINT4:
    case nvinfer1::DataType::kFP4: return (vol + 1) / 2;
    }
    assert(false && "Unknown element type");
}

int64_t volume(nvinfer1::Dims const& dims, int32_t start, int32_t stop)
{
    assert(start >= 0);
    assert(start <= stop);
    assert(stop <= dims.nbDims);
    assert(std::all_of(dims.d + start, dims.d + stop, [](int32_t x) { return x >= 0; }));
    return std::accumulate(dims.d + start, dims.d + stop, int64_t{1}, std::multiplies<int64_t>{});
}

int64_t volume(nvinfer1::Dims const& d)
{
    return std::accumulate(d.d, d.d + d.nbDims, int64_t{1}, std::multiplies<int64_t>{});
}

#endif // __USE_CUDA__

size_t get_feature_id(const String& name, const nlohmann::json& params) {
  auto h1 = std::hash<String>()(name);
  auto h2 = std::hash<nlohmann::json>{}(params);
  h2 ^= h1 + 0x9e3779b9 + (h2 << 6) + (h2 >> 2);
  return h2;
}

std::pair<double, double> getMemoryInfo()
{
    double memory_usage = 0;
    double total_mem = 0;
#ifdef __linux__
    String result;
    if (!RunCommand("free", result)) {
        return {0, 0};
    }
    std::istringstream iss(result);
    String line;
    int lineNum = 0;
    while (std::getline(iss, line)) {
        lineNum++;
        if (line.find("Mem:") == std::string::npos)
            continue;

        break;
    }
    if (line.empty())
      return {0, 0};
    
    Vector<String> info;
    split(line, info, " ");
    memory_usage = std::stol(info[2]);
    total_mem = std::stol(info[1]);
#endif
    return std::make_pair(memory_usage, total_mem);
}

double getTotalMemoryMB() {
#ifdef __linux__
    String result;
    if (!RunCommand("free", result)) {
        return 0.0;
    }
    std::istringstream iss(result);
    String line;
    while (std::getline(iss, line)) {
        if (line.find("Mem:") == std::string::npos)
            continue;

        Vector<String> info;
        split(line, info, " ");
        if (info.size() < 3)
            return 0.0;

        // free 的 Mem: 行单位是 KB，折成 MB
        try {
            return std::stod(info[1]) / 1024.0;
        } catch (...) {
            return 0.0;
        }
    }
#elif defined(_WIN32)
    MEMORYSTATUSEX memstat;
    memstat.dwLength = sizeof(memstat);
    if (GlobalMemoryStatusEx(&memstat)) {
        return static_cast<double>(memstat.ullTotalPhys) / (1024.0 * 1024.0);
    }
#endif
    return 0.0;
}

double getProcessRSS() {
#ifdef __linux__
    // 读 /proc/self/status 的 VmRSS 行，单位 kB → 转 MB
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return 0.0;
    char line[256];
    double rss_kb = 0.0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            // 格式: "VmRSS:    12345 kB\n"
            rss_kb = strtod(line + 6, nullptr);
            break;
        }
    }
    fclose(f);
    return rss_kb / 1024.0;
#elif defined(_WIN32)
    // Windows: GetProcessMemoryInfo → WorkingSetSize
    HANDLE hProcess = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(hProcess, &pmc, sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
#else
    return 0.0;
#endif
}

int getProcessThreadCount() {
#ifdef __linux__
    // /proc/self/status 的 "Threads:  123" 行
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    int threads = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "Threads:", 8) == 0) {
            threads = (int)strtol(line + 8, nullptr, 10);
            break;
        }
    }
    fclose(f);
    return threads;
#elif defined(_WIN32)
    DWORD_PTR processMask = 0, systemMask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask)) {
        // 统计掩码中置位的位数作为可用核心数
        int count = 0;
        for (size_t i = 0; i < sizeof(processMask) * 8; ++i) {
            if (processMask & (DWORD_PTR(1) << i)) ++count;
        }
        return count;
    }
    return 0;
#else
    return 0;
#endif
}

int countChildProcesses(const std::string& comm_prefix) {
#ifdef __linux__
    // 遍历 /proc，解析 /proc/<pid>/stat 的 ppid(第 4 字段) 与 comm(第 2 字段)
    // 统计 ppid == getpid() 且 comm 以 comm_prefix 开头的子进程
    DIR* dir = opendir("/proc");
    if (!dir) return 0;
    const pid_t self = getpid();
    int count = 0;
    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char path[128];
        snprintf(path, sizeof(path), "/proc/%s/stat", ent->d_name);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        char buf[1024];
        size_t nread = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        if (nread == 0) continue;
        buf[nread] = '\0';

        // 格式: pid (comm) state ppid ...
        char* open_paren = strchr(buf, '(');
        char* close_paren = open_paren ? strrchr(buf, ')') : nullptr;
        if (!open_paren || !close_paren || close_paren < open_paren + 2) continue;

        std::string comm(open_paren + 1, close_paren - open_paren - 1);
        if (!comm_prefix.empty() && comm.compare(0, comm_prefix.size(), comm_prefix) != 0) continue;

        // close_paren 之后是 " state ppid ..."
        char* p = close_paren + 1;
        while (*p == ' ') ++p;
        while (*p && *p != ' ') ++p;   // 跳过 state
        while (*p == ' ') ++p;
        long ppid = strtol(p, nullptr, 10);
        if (ppid == (long)self) ++count;
    }
    closedir(dir);
    return count;
#else
    (void)comm_prefix;
    return 0;
#endif
}

bool get_system_status(nlohmann::json&  status) {
    String result;
    if (!RunCommand("vmstat 1 1", result)) {
        return false;
    }
    std::istringstream iss(result);
    String line;
    int lineNum = 0;
    while (std::getline(iss, line)) {
        lineNum++;
        if (lineNum <= 2)
            continue;

        break;
    }
    Vector<String> info;
    split(line, info, " ");
    auto id = std::stoi(info[14]); // idle
    // CPU
    status["cpu"] = (100.0 - id) / 100.0;
    // memory
    status["mem"] = getMemoryInfo();
    return true;
}

void strategy_log(const String& strategy, const String& info) {
    auto sock = Server::GetSocket();
    auto msg = format_sse("strategy", { {"message", info} });
    nng_send(sock, msg.data(), msg.size(), NNG_FLAG_NONBLOCK);
}

void strategy_error(const String& strategy, const String& info) {
    auto sock = Server::GetSocket();
    auto msg = format_sse("strategy", { {"message", info}, {"type","error"} });
    nng_send(sock, msg.data(), msg.size(), NNG_FLAG_NONBLOCK);
}

std::string toInternalSymbol(const std::string& symbol) {
    auto dot = symbol.find('.');
    if (dot == std::string::npos) {
        // 纯数字代码，根据前缀推断交易所
        if (symbol.empty()) return symbol;
        if (symbol[0] == '6' || symbol[0] == '5') return "sh." + symbol;
        return "sz." + symbol;
    }
    std::string first = symbol.substr(0, dot);
    std::string second = symbol.substr(dot + 1);
    // 先检查 dot 前是否已经是市场前缀（内部格式 sh.600111 / sz.000001）
    std::string firstLower = first;
    std::transform(firstLower.begin(), firstLower.end(), firstLower.begin(), ::tolower);
    if (firstLower == "sh" || firstLower == "sz" || firstLower == "bj") {
        return firstLower + "." + second;
    }
    // 外部格式：代码.市场（600111.SH / 000001.SZSE）
    std::transform(second.begin(), second.end(), second.begin(), ::tolower);
    if (second == "sh" || second == "sse") return "sh." + first;
    if (second == "sz" || second == "szse") return "sz." + first;
    if (second == "bj") return "bj." + first;
    return second + "." + first;
}

std::string toExternalSymbol(const std::string& symbol) {
    const std::string internal = toInternalSymbol(symbol);
    const size_t dot = internal.find('.');
    if (dot == std::string::npos) return internal;
    const std::string prefix = internal.substr(0, dot);
    const std::string code = internal.substr(dot + 1);
    if (prefix != "sh" && prefix != "sz" && prefix != "bj") return internal;
    std::string ex = prefix;
    for (auto& c : ex) c = static_cast<char>(::toupper(static_cast<unsigned char>(c)));
    return code + "." + ex;
}

std::vector<std::string> normalizeSymbols(const std::vector<std::string>& symbols) {
    std::vector<std::string> normalized;
    normalized.reserve(symbols.size());
    for (const std::string& raw : symbols) {
        const std::string sym = trim(raw);
        if (sym.empty()) continue;
        const std::string external = toExternalSymbol(sym);
        if (external.empty()) continue;
        normalized.push_back(external);
    }
    std::sort(normalized.begin(), normalized.end());
    normalized.erase(std::unique(normalized.begin(), normalized.end()), normalized.end());
    return normalized;
}

bool IsBShareConstituent(const std::string& code, const std::string& board) {
    const std::string c = trim(code);
    if (c.size() == 6 && c.compare(0, 3, "900") == 0) return true;
    const std::string b = trim(board);
    return !b.empty() && (b[0] == 'B' || b.rfind("B股", 0) == 0);
}


/// 读数字参数，缺失 / 类型不符时返回 dflt
double readNumber(const nlohmann::json& params, const char* key, double dflt) {
    const auto* v = findValue(params, key);
    return (v && v->is_number()) ? v->get<double>() : dflt;
}

/// 读整数参数，缺失 / 类型不符时返回 dflt
int readInt(const nlohmann::json& params, const char* key, int dflt) {
    const auto* v = findValue(params, key);
    return (v && v->is_number()) ? v->get<int>() : dflt;
}

/// 读布尔参数，缺失 / 类型不符时返回 dflt
bool readBool(const nlohmann::json& params, const char* key, bool dflt) {
    const auto* v = findValue(params, key);
    return (v && v->is_boolean()) ? v->get<bool>() : dflt;
}

/// 读字符串参数，缺失 / 类型不符时返回 dflt
String readString(const nlohmann::json& params, const char* key,
                         const String& dflt) {
    const auto* v = findValue(params, key);
    return (v && v->is_string()) ? static_cast<String>(*v) : dflt;
}