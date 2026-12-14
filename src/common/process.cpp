// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE  // kill(), setpgid() etc. under strict -std=c++17 (Cygwin, musl)
#endif

#include "common/process.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <mutex>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
extern char** environ;
#endif

namespace mcpp {

#ifdef _WIN32

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// Quoting rules of CommandLineToArgvW / the MSVC runtime. Arguments holding
// cmd.exe metacharacters are quoted too, because most commands run via cmd.
std::string quote_arg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"&|<>^()") == std::string::npos) return a;
    std::string out = "\"";
    for (auto it = a.begin();; ++it) {
        size_t backslashes = 0;
        while (it != a.end() && *it == '\\') {
            ++it;
            ++backslashes;
        }
        if (it == a.end()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (*it == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(*it);
        }
    }
    out.push_back('"');
    return out;
}

bool ends_with_ci(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return std::equal(suffix.rbegin(), suffix.rend(), s.rbegin(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
}

std::wstring upper(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towupper(c));
    return s;
}

// Parent environment + overrides, as a sorted, double-NUL-terminated block.
std::wstring build_env_block(const std::map<std::string, std::string>& overrides) {
    std::map<std::wstring, std::pair<std::wstring, std::wstring>> vars;  // KEY -> (Key, value)
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
            std::wstring entry(p);
            size_t eq = entry.find(L'=', 1);  // entries like "=C:=C:\" start with '='
            if (eq == std::wstring::npos) continue;
            std::wstring key = entry.substr(0, eq);
            vars[upper(key)] = {key, entry.substr(eq + 1)};
        }
        FreeEnvironmentStringsW(env);
    }
    for (const auto& [k, v] : overrides) {
        std::wstring key = widen(k);
        vars[upper(key)] = {key, widen(v)};
    }
    std::wstring block;
    for (const auto& [_, kv] : vars) {
        block += kv.first + L"=" + kv.second;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

std::string last_error_text(const char* what) {
    DWORD err = GetLastError();
    char buf[512] = {0};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0, buf,
                   sizeof buf, nullptr);
    std::string msg = buf;
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
    return std::string(what) + " failed (" + std::to_string(err) + "): " + msg;
}

void close_h(HANDLE& h) {
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = nullptr;
}

}  // namespace

struct Process::Impl {
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    HANDLE in_w = nullptr;
    HANDLE out_r = nullptr;
    DWORD pid = 0;
};

Process::Process() : impl_(std::make_unique<Impl>()) {}

Process::~Process() {
    terminate();
    close_h(impl_->in_w);
    close_h(impl_->out_r);
}

void Process::start(const ProcessSpec& spec) {
    // .exe/.com start directly; anything else (npx, uvx, python, .cmd/.bat
    // scripts) goes through cmd.exe, which resolves PATHEXT.
    std::string cmdline;
    if (ends_with_ci(spec.command, ".exe") || ends_with_ci(spec.command, ".com")) {
        cmdline = quote_arg(spec.command);
        for (const auto& a : spec.args) cmdline += " " + quote_arg(a);
    } else {
        std::string inner = quote_arg(spec.command);
        for (const auto& a : spec.args) inner += " " + quote_arg(a);
        char comspec[MAX_PATH] = {0};
        DWORD n = GetEnvironmentVariableA("ComSpec", comspec, MAX_PATH);
        std::string shell = (n > 0 && n < MAX_PATH) ? std::string(comspec) : std::string("cmd.exe");
        cmdline = quote_arg(shell) + " /d /s /c \"" + inner + "\"";
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_h = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) throw std::runtime_error(last_error_text("CreatePipe"));
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
        close_h(in_r);
        close_h(in_w);
        throw std::runtime_error(last_error_text("CreatePipe"));
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE parent_err = GetStdHandle(STD_ERROR_HANDLE);
    if (parent_err && parent_err != INVALID_HANDLE_VALUE) {
        DuplicateHandle(GetCurrentProcess(), parent_err, GetCurrentProcess(), &err_h, 0, TRUE,
                        DUPLICATE_SAME_ACCESS);
    }
    if (!err_h) {
        err_h = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0,
                            nullptr);
    }

    auto cleanup_child_ends = [&] {
        close_h(in_r);
        close_h(out_w);
        close_h(err_h);
    };

    // Hand the child exactly these three handles, so pipes of other upstreams
    // started concurrently never leak into it (which would keep them open).
    HANDLE inherit[3] = {in_r, out_w, err_h};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr,
                                   nullptr)) {
        cleanup_child_ends();
        close_h(in_w);
        close_h(out_r);
        throw std::runtime_error(last_error_text("UpdateProcThreadAttribute"));
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err_h;
    si.lpAttributeList = attrs;

    std::wstring wcmd = widen(cmdline);
    std::wstring wcwd = widen(spec.cwd);
    std::wstring env_block;
    if (!spec.env.empty()) env_block = build_env_block(spec.env);

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE,
                             CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                 EXTENDED_STARTUPINFO_PRESENT,
                             env_block.empty() ? nullptr : env_block.data(),
                             wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    cleanup_child_ends();
    if (!ok) {
        std::string err = last_error_text("CreateProcess");
        close_h(in_w);
        close_h(out_r);
        throw std::runtime_error(err + " [" + cmdline + "]");
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
        if (!AssignProcessToJobObject(job, pi.hProcess)) close_h(job);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    impl_->process = pi.hProcess;
    impl_->pid = pi.dwProcessId;
    impl_->job = job;
    impl_->in_w = in_w;
    impl_->out_r = out_r;
}

bool Process::write_all(const std::string& data) {
    if (!impl_->in_w) return false;
    const char* p = data.data();
    size_t left = data.size();
    while (left > 0) {
        DWORD written = 0;
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(left, 1 << 20));
        if (!WriteFile(impl_->in_w, p, chunk, &written, nullptr)) return false;
        p += written;
        left -= written;
    }
    return true;
}

long Process::read_some(char* buf, size_t n) {
    if (!impl_->out_r) return -1;
    DWORD got = 0;
    if (!ReadFile(impl_->out_r, buf, static_cast<DWORD>(std::min<size_t>(n, 1 << 20)), &got, nullptr)) {
        return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
    }
    return static_cast<long>(got);
}

void Process::close_stdin() { close_h(impl_->in_w); }

bool Process::wait_exit(const std::atomic<int>& grace_ms) {
    if (!impl_->process) return true;
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        if (WaitForSingleObject(impl_->process, 20) == WAIT_OBJECT_0) {
            terminate();  // what it left behind in its job, and the handles
            return true;
        }
        if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(grace_ms.load())) return false;
    }
}

void Process::terminate() {
    if (impl_->job) {
        TerminateJobObject(impl_->job, 1);
    } else if (impl_->process) {
        TerminateProcess(impl_->process, 1);
    }
    if (impl_->process) {
        WaitForSingleObject(impl_->process, 3000);
        close_h(impl_->process);
    }
    close_h(impl_->job);
}

long Process::pid() const { return static_cast<long>(impl_->pid); }

#else  // POSIX

namespace {
std::mutex g_spawn_mu;  // pipe() + fork() must not interleave with another spawn

void set_cloexec(int fd) { fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC); }
}  // namespace

struct Process::Impl {
    pid_t pid = -1;
    int in_w = -1;
    int out_r = -1;
};

Process::Process() : impl_(std::make_unique<Impl>()) {}

Process::~Process() {
    terminate();
    if (impl_->in_w >= 0) ::close(impl_->in_w);
    if (impl_->out_r >= 0) ::close(impl_->out_r);
}

void Process::start(const ProcessSpec& spec) {
    std::vector<std::string> argv_s{spec.command};
    argv_s.insert(argv_s.end(), spec.args.begin(), spec.args.end());
    std::vector<char*> argv;
    for (auto& s : argv_s) argv.push_back(s.data());
    argv.push_back(nullptr);

    std::map<std::string, std::string> vars;
    for (char** e = environ; e && *e; ++e) {
        std::string entry(*e);
        size_t eq = entry.find('=');
        if (eq != std::string::npos) vars[entry.substr(0, eq)] = entry.substr(eq + 1);
    }
    for (const auto& [k, v] : spec.env) vars[k] = v;
    std::vector<std::string> env_s;
    for (const auto& [k, v] : vars) env_s.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& s : env_s) envp.push_back(s.data());
    envp.push_back(nullptr);

    std::lock_guard<std::mutex> lk(g_spawn_mu);
    int inp[2], outp[2];
    if (pipe(inp) != 0) throw std::runtime_error(std::string("pipe: ") + std::strerror(errno));
    if (pipe(outp) != 0) {
        ::close(inp[0]);
        ::close(inp[1]);
        throw std::runtime_error(std::string("pipe: ") + std::strerror(errno));
    }
    for (int fd : {inp[0], inp[1], outp[0], outp[1]}) set_cloexec(fd);

    pid_t pid = fork();
    if (pid < 0) {
        for (int fd : {inp[0], inp[1], outp[0], outp[1]}) ::close(fd);
        throw std::runtime_error(std::string("fork: ") + std::strerror(errno));
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(inp[0], 0);
        dup2(outp[1], 1);
        if (!spec.cwd.empty() && chdir(spec.cwd.c_str()) != 0) _exit(127);
        environ = envp.data();
        execvp(argv[0], argv.data());
        _exit(127);
    }
    ::close(inp[0]);
    ::close(outp[1]);
    impl_->pid = pid;
    impl_->in_w = inp[1];
    impl_->out_r = outp[0];
}

bool Process::write_all(const std::string& data) {
    if (impl_->in_w < 0) return false;
    const char* p = data.data();
    size_t left = data.size();
    while (left > 0) {
        ssize_t n = ::write(impl_->in_w, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n;
        left -= static_cast<size_t>(n);
    }
    return true;
}

long Process::read_some(char* buf, size_t n) {
    if (impl_->out_r < 0) return -1;
    for (;;) {
        ssize_t r = ::read(impl_->out_r, buf, n);
        if (r < 0 && errno == EINTR) continue;
        return static_cast<long>(r);
    }
}

void Process::close_stdin() {
    if (impl_->in_w >= 0) ::close(impl_->in_w);
    impl_->in_w = -1;
}

bool Process::wait_exit(const std::atomic<int>& grace_ms) {
    pid_t pid = impl_->pid;
    if (pid <= 0) return true;
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        pid_t r = waitpid(pid, nullptr, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) {
            impl_->pid = -1;
            if (::kill(-pid, SIGTERM) == 0) {  // it left processes behind in its group: same ending as terminate()
                for (int i = 0; i < 30 && ::kill(-pid, 0) == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
                ::kill(-pid, SIGKILL);
            }
            return true;
        }
        if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(grace_ms.load())) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void Process::terminate() {
    pid_t pid = impl_->pid;
    if (pid <= 0) return;
    impl_->pid = -1;
    ::kill(-pid, SIGTERM);
    for (int i = 0; i < 30; ++i) {
        if (waitpid(pid, nullptr, WNOHANG) == pid) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(-pid, SIGKILL);
    waitpid(pid, nullptr, 0);
}

long Process::pid() const { return static_cast<long>(impl_->pid); }

#endif

}  // namespace mcpp
