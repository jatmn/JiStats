#include "CodexAccount.hpp"

#include <windows.h>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>
#include <type_traits>

namespace JiStats::CodexAccount {
namespace {
using Clock = std::chrono::steady_clock;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

struct Pipe {
    Handle reader{nullptr, CloseHandle};
    Handle writer{nullptr, CloseHandle};

    bool open(SECURITY_ATTRIBUTES& security) {
        HANDLE read = nullptr, write = nullptr;
        if (!CreatePipe(&read, &write, &security, 4096))
            return false;
        reader.reset(read);
        writer.reset(write);
        return true;
    }
};

// Only send fixed, small requests. The combined writes fit in a single pipe buffer.
bool sendMessage(HANDLE input, std::string_view message) {
    DWORD written = 0;
    return WriteFile(input, message.data(), static_cast<DWORD>(message.size()), &written, nullptr) &&
           written == message.size();
}

Reply receiveResult(HANDLE output, int id, Clock::time_point deadline) {
    std::string pending;
    size_t budget = 256 * 1024;
    while (budget && Clock::now() < deadline) {
        DWORD available = 0;
        if (!PeekNamedPipe(output, nullptr, 0, nullptr, &available, nullptr))
            return Failure::Disconnected;
        if (available == 0) {
            Sleep(15);
            continue;
        }
        char bytes[4096];
        DWORD count = 0;
        if (!ReadFile(output, bytes, sizeof(bytes), &count, nullptr) || !count)
            return Failure::Disconnected;
        if (count > budget)
            return Failure::Oversized;
        budget -= count;
        pending.append(bytes, count);
        size_t start = 0;
        for (size_t end; (end = pending.find('\n', start)) != std::string::npos; start = end + 1) {
            JsonValue message;
            if (!JsonParser::parse(pending.substr(start, end - start), message) || !message.isObject())
                return Failure::Protocol;
            const auto* requestId = message.getMember("id");
            if (!requestId || !requestId->isNumber() || requestId->getNumber() != id || message.getMember("method"))
                continue;
            const auto* result = message.getMember("result");
            if (const auto* error = message.getMember("error"))
                return classifyRpcError(*error);
            if (!result || !result->isObject())
                return Failure::Protocol;
            return *result;
        }
        pending.erase(0, start);
    }
    return budget ? Failure::TimedOut : Failure::Oversized;
}
} // namespace

Failure classifyRpcError(const JsonValue& error) {
    // Use only standard JSON-RPC codes. Server messages and data can contain private details.
    const auto* code = error.getMember("code");
    if (!code || !code->isNumber())
        return Failure::Protocol;
    const auto value = code->getNumber();
    if (value == -32601)
        return Failure::Unsupported;
    if (value == -32700 || value == -32600 || value == -32602)
        return Failure::InvalidRequest;
    if (value == -32603)
        return Failure::Internal;
    return Failure::Rejected;
}

std::wstring configuredExecutable() {
    constexpr auto name = L"JISTATS_CODEX_EXE";
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size)
        return {};
    std::wstring path(size, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, path.data(), size);
    if (!length || length >= size)
        return {};
    path.resize(length);
    return path;
}

Reply readLimits(const std::wstring& executable) {
    const std::filesystem::path path(executable);
    if (!path.is_absolute() || executable.size() < 3 || executable[1] != L':' ||
        _wcsicmp(path.filename().c_str(), L"codex.exe") != 0 || executable.find(L'"') != std::wstring::npos)
        return Failure::InvalidPath;

    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    Pipe input, output;
    HANDLE sink =
        CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr);
    if (sink == INVALID_HANDLE_VALUE)
        return Failure::Launch;
    Handle errors(sink, CloseHandle);
    if (!input.open(security) || !output.open(security))
        return Failure::Launch;

    // Keep unrelated app handles out of the child and terminate its entire job on every exit path.
    Handle job(CreateJobObjectW(nullptr, nullptr), CloseHandle);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return Failure::Launch;

    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!size || !InitializeProcThreadAttributeList(list, 1, 0, &size))
        return Failure::Launch;
    std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, decltype(&DeleteProcThreadAttributeList)>
        attributes(list, DeleteProcThreadAttributeList);
    HANDLE handles[]{input.reader.get(), output.writer.get(), errors.get()};
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr,
                                   nullptr))
        return Failure::Launch;

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.reader.get();
    startup.StartupInfo.hStdOutput = output.writer.get();
    startup.StartupInfo.hStdError = errors.get();
    startup.lpAttributeList = list;
    PROCESS_INFORMATION child{};
    auto command = L"\"" + executable + L"\" app-server";
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                        path.parent_path().c_str(), &startup.StartupInfo, &child))
        return Failure::Launch;
    Handle process(child.hProcess, CloseHandle), thread(child.hThread, CloseHandle);
    if (!AssignProcessToJobObject(job.get(), process.get())) {
        TerminateProcess(process.get(), 1);
        return Failure::Launch;
    }
    input.reader.reset();
    output.writer.reset();
    const auto deadline = Clock::now() + std::chrono::seconds(8);
    if (ResumeThread(thread.get()) == static_cast<DWORD>(-1))
        return Failure::Launch;
    if (!sendMessage(input.writer.get(),
                     R"({"method":"initialize","id":1,"params":{"clientInfo":{"name":"jistats","version":"1.0"}}})"
                     "\n"))
        return Failure::Disconnected;
    const auto initialized = receiveResult(output.reader.get(), 1, deadline);
    if (const auto* failure = std::get_if<Failure>(&initialized))
        return *failure;
    if (!sendMessage(input.writer.get(), R"({"method":"initialized","params":{}})"
                                         "\n"
                                         R"({"method":"account/rateLimits/read","id":2})"
                                         "\n"))
        return Failure::Disconnected;
    auto result = receiveResult(output.reader.get(), 2, deadline);
    input.writer.reset();
    WaitForSingleObject(process.get(), 250);
    return result;
}
} // namespace JiStats::CodexAccount
