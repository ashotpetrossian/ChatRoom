#include "process_launcher.hpp"

#include <filesystem>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace chat::gui {

namespace {

#if defined(_WIN32)
std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

// Proper CommandLineToArgvW-compliant escaping prevents any flag or quote injection.
std::wstring quote_win32_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out;
    out.push_back(L'"');
    for (std::size_t i = 0; i < arg.size(); ++i) {
        std::size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back(L'"');
    return out;
}

std::filesystem::path current_exe_dir() {
    std::wstring buf(260, L'\0');
    while (true) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return std::filesystem::current_path();
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return std::filesystem::path(buf).parent_path();
        }
        if (buf.size() >= 32768) {
            return std::filesystem::current_path();
        }
        buf.resize(buf.size() * 2);
    }
}
#else
std::filesystem::path current_exe_dir() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            return std::filesystem::path(buf.c_str()).parent_path();
        }
    }
#else
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        return p.parent_path();
    }
#endif
    return std::filesystem::current_path();
}
#endif

} // namespace

bool launch_client_window(
    const std::string& host,
    std::uint16_t port,
    const std::string& suggested_name,
    int cascade_index,
    std::string& error_out) {
    const std::string connect_host =
        (host == "0.0.0.0") ? std::string("127.0.0.1")
                            : (host == "::" ? std::string("::1") : host);

#if defined(_WIN32)
    const std::filesystem::path exe = current_exe_dir() / L"chat_client_gui.exe";
#else
    const std::filesystem::path exe = current_exe_dir() / "chat_client_gui";
#endif
    std::error_code ec;
    if (!std::filesystem::exists(exe, ec) || ec) {
        error_out = "Could not find sibling executable: " + exe.string();
        return false;
    }

#if defined(_WIN32)
    const std::wstring exe_w = exe.wstring();
    const std::vector<std::wstring> args = {
        exe_w,
        L"--host", utf8_to_wide(connect_host),
        L"--port", std::to_wstring(port),
        L"--name", utf8_to_wide(suggested_name),
        L"--cascade", std::to_wstring(cascade_index),
        L"--autoconnect",
    };

    std::wstring cmdline;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i > 0) {
            cmdline.push_back(L' ');
        }
        cmdline += quote_win32_arg(args[i]);
    }
    std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(
            exe_w.c_str(),
            mutable_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NEW_PROCESS_GROUP,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        error_out = "CreateProcessW failed with Win32 error " + std::to_string(GetLastError());
        return false;
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
#else
    // Pre-build all argv buffers BEFORE fork() so child only executes async-signal-safe syscalls.
    const std::string exe_s = exe.string();
    const std::string port_s = std::to_string(port);
    const std::string casc_s = std::to_string(cascade_index);
    std::string flag_host = "--host";
    std::string val_host = connect_host;
    std::string flag_port = "--port";
    std::string flag_name = "--name";
    std::string val_name = suggested_name;
    std::string flag_casc = "--cascade";
    std::string flag_auto = "--autoconnect";

    std::vector<char*> argv = {
        const_cast<char*>(exe_s.c_str()),
        flag_host.data(), val_host.data(),
        flag_port.data(), const_cast<char*>(port_s.c_str()),
        flag_name.data(), val_name.data(),
        flag_casc.data(), const_cast<char*>(casc_s.c_str()),
        flag_auto.data(),
        nullptr
    };

    const long max_fd = sysconf(_SC_OPEN_MAX);
    const int fd_limit = (max_fd > 0 && max_fd < 4096) ? static_cast<int>(max_fd) : 1024;

    // Double-fork detaches grandchild so no <defunct> zombies accumulate when client windows close.
    const pid_t pid = fork();
    if (pid < 0) {
        error_out = "fork() failed";
        return false;
    }
    if (pid == 0) {
        if (setsid() < 0) {
            _exit(126);
        }
        const pid_t grand = fork();
        if (grand < 0) {
            _exit(126);
        }
        if (grand > 0) {
            _exit(0);
        }
        // Close inherited sockets & SQLite file descriptors in grandchild before exec
#if defined(__linux__) && defined(SYS_close_range)
        if (syscall(SYS_close_range, 3u, ~0u, 0u) != 0) {
            for (int fd = 3; fd < fd_limit; ++fd) close(fd);
        }
#else
        for (int fd = 3; fd < fd_limit; ++fd) {
            close(fd);
        }
#endif
        execv(exe_s.c_str(), argv.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return true;
#endif
}

} // namespace chat::gui
