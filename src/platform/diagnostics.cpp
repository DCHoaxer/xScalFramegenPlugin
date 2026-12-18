#include "plugin_log.hpp"
#include "platform/diagnostics.hpp"

#include <array>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cwchar>
#include <mutex>
#include <string>
#include <cstdint>

#include <MinHook.h>

namespace fallout76::dlssFrameGen {
namespace {

std::atomic<const XScalHost*> hostLog{};
std::atomic<std::uint64_t> currentLogRevision{};
std::mutex logMutex;
std::string logLines;

}

void setHostLog(const XScalHost* host) noexcept
{
    hostLog.store(host, std::memory_order_release);
}

namespace diagnostics {

namespace {

void writeMessage(std::string_view message, bool sendToHost) noexcept
{
    const auto* host = hostLog.load(std::memory_order_acquire);
    if (host == nullptr)
        return;

    try {
        // Leave room for the plugin name in xScal's formatting buffer.
        constexpr std::size_t maximumLineBytes = 700;
        std::string text;
        text.reserve((std::min)(message.size(), maximumLineBytes));
        bool pendingSpace = false;
        for (std::size_t index = 0; index < message.size();) {
            if (message[index] == '\x1b') {
                ++index;
                if (index < message.size() && message[index] == '[') {
                    ++index;
                    while (index < message.size()) {
                        const char character = message[index++];
                        if (character >= '@' && character <= '~')
                            break;
                    }
                } else if (index < message.size() && message[index] == ']') {
                    ++index;
                    while (index < message.size()) {
                        if (message[index++] == '\a')
                            break;
                        if (message[index - 1] == '\x1b' &&
                            index < message.size() && message[index] == '\\') {
                            ++index;
                            break;
                        }
                    }
                }
                continue;
            }
            const auto first = static_cast<unsigned char>(message[index]);
            if (first <= ' ' || first == '\x7f') {
                pendingSpace = !text.empty();
                ++index;
                continue;
            }
            const std::size_t bytes = first < 0x80 ? 1 : first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
            if (bytes > message.size() - index ||
                text.size() + bytes + (pendingSpace ? 1 : 0) > maximumLineBytes)
                break;
            if (pendingSpace)
                text.push_back(' ');
            pendingSpace = false;
            text.append(message.substr(index, bytes));
            index += bytes;
        }
        if (text.empty())
            return;
        {
            std::scoped_lock lock(logMutex);
            logLines.append(text);
            logLines.push_back('\n');
            constexpr std::size_t maximumLogBytes = 32768;
            if (logLines.size() > maximumLogBytes) {
                // drop a block instead of shifting text on every line once full
                constexpr std::size_t retainedLogBytes = maximumLogBytes * 3 / 4;
                const auto end = logLines.find('\n', logLines.size() - retainedLogBytes);
                logLines.erase(0, end + 1);
            }
            currentLogRevision.fetch_add(1, std::memory_order_release);
        }
        if (sendToHost)
            host->log(host->context, text.c_str());
    } catch (...) {
        // Logging must not throw into the renderer or the SDK's log callback.
    }
}

void writeWide(std::wstring_view message, bool sendToHost) noexcept
{
    std::array<char, 8192> text{};
    const auto length = static_cast<int>((message.size() < 2000) ? message.size() : 2000);
    const int written = WideCharToMultiByte(CP_UTF8, 0, message.data(), length,
        text.data(), static_cast<int>(text.size()) - 1, nullptr, nullptr);
    if (written > 0 || message.empty())
        writeMessage(std::string_view(text.data(), static_cast<std::size_t>(written)), sendToHost);
}

void writeFormatted(const wchar_t* format, va_list arguments, bool sendToHost) noexcept
{
    if (format == nullptr)
        return;

    std::array<wchar_t, 2048> text{};
    const int written = _vsnwprintf_s(
        text.data(), text.size(), _TRUNCATE, format, arguments);
    const std::size_t length = written >= 0
        ? static_cast<std::size_t>(written)
        : wcsnlen_s(text.data(), text.size());
    if (length != 0)
        writeWide(std::wstring_view(text.data(), length), sendToHost);
}

}

void write(std::string_view message) noexcept
{
    writeMessage(message, true);
}

std::uint64_t logRevision() noexcept
{
    return currentLogRevision.load(std::memory_order_acquire);
}

std::string logText()
{
    std::scoped_lock lock(logMutex);
    return logLines;
}

void write(std::wstring_view message) noexcept
{
    writeWide(message, true);
}

void writeFormat(const wchar_t* format, ...) noexcept
{
    if (format == nullptr)
        return;

    va_list arguments;
    va_start(arguments, format);
    writeFormatted(format, arguments, true);
    va_end(arguments);
}

void writeError(std::wstring_view operation, HRESULT result) noexcept
{
    std::array<wchar_t, 2048> text{};
    const int length = static_cast<int>((operation.size() < 1900) ? operation.size() : 1900);
    const int written = swprintf_s(text.data(), text.size(), L"%.*s failed (0x%08lX)",
        length, operation.data(), static_cast<unsigned long>(result));
    if (written > 0)
        write(std::wstring_view(text.data(), static_cast<std::size_t>(written)));
}

namespace {

// Writes "module+0xoffset", or the raw address when no module contains it.
void describeAddress(std::uint64_t address, wchar_t* text, std::size_t size) noexcept
{
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH]{};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address), &module) &&
        GetModuleFileNameW(module, path, MAX_PATH) != 0) {
        const wchar_t* name = wcsrchr(path, L'\\');
        swprintf_s(text, size, L"%s+0x%llX", name ? name + 1 : path,
            address - reinterpret_cast<std::uint64_t>(module));
        return;
    }
    swprintf_s(text, size, L"0x%llX", address);
}

// Unwinds from `context` with the x64 unwind tables. Stops at the first
// frame it cannot read.
std::size_t walkStack(const CONTEXT& start, std::uint64_t* frames, std::size_t capacity) noexcept
{
    CONTEXT context = start;
    std::size_t count = 0;
    __try {
        while (count < capacity && context.Rip != 0) {
            frames[count++] = context.Rip;
            DWORD64 imageBase = 0;
            auto* function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
            if (function == nullptr) {
                context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
                context.Rsp += 8;
                continue;
            }
            void* handlerData = nullptr;
            DWORD64 establisherFrame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context,
                &handlerData, &establisherFrame, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}

void writeStack(const std::uint64_t* frames, std::size_t count) noexcept
{
    for (std::size_t index = 0; index < count; ++index) {
        wchar_t location[MAX_PATH + 32]{};
        describeAddress(frames[index], location, std::size(location));
        writeFormat(L"  #%zu %s", index, location);
    }
}

std::atomic<std::uint32_t> loggedExceptions{};

HMODULE moduleOf(const void* address) noexcept
{
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(address), &module);
    return module;
}

bool isFatal(DWORD code) noexcept
{
    switch (code) {
    // Fallout76.exe raises and handles illegal-instruction and C++ exceptions at startup, skip those.
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_IN_PAGE_ERROR:
    case 0xC0000374: // STATUS_HEAP_CORRUPTION
    case 0xC0000409: // STATUS_STACK_BUFFER_OVERRUN, raised by __fastfail
        return true;
    default:
        return false;
    }
}

LONG CALLBACK logException(EXCEPTION_POINTERS* pointers) noexcept
{
    const EXCEPTION_RECORD& record = *pointers->ExceptionRecord;
    // the game's startup probes raise illegal-instruction in Fallout76.exe; from other modules it's a compiler trap.
    const bool trap = record.ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION &&
        reinterpret_cast<HMODULE>(GetModuleHandleW(nullptr)) != moduleOf(record.ExceptionAddress);
    if ((!isFatal(record.ExceptionCode) && !trap) ||
        loggedExceptions.fetch_add(1, std::memory_order_relaxed) >= 16)
        return EXCEPTION_CONTINUE_SEARCH;

    const CONTEXT& context = *pointers->ContextRecord;
    wchar_t location[MAX_PATH + 32]{};
    describeAddress(reinterpret_cast<std::uint64_t>(record.ExceptionAddress), location,
        std::size(location));
    writeFormat(L"Exception 0x%08lX at %s thread=%lu info=[0x%llX 0x%llX]",
        record.ExceptionCode, location, GetCurrentThreadId(),
        record.NumberParameters > 0 ? record.ExceptionInformation[0] : 0ull,
        record.NumberParameters > 1 ? record.ExceptionInformation[1] : 0ull);
    writeFormat(L"  rax=%llX rbx=%llX rcx=%llX rdx=%llX rsi=%llX rdi=%llX",
        context.Rax, context.Rbx, context.Rcx, context.Rdx, context.Rsi, context.Rdi);
    writeFormat(L"  r8=%llX r9=%llX r10=%llX r11=%llX rsp=%llX rbp=%llX",
        context.R8, context.R9, context.R10, context.R11, context.Rsp, context.Rbp);
    std::uint64_t frames[24]{};
    writeStack(frames, walkStack(context, frames, std::size(frames)));
    return EXCEPTION_CONTINUE_SEARCH;
}

using NtTerminateProcessFunction = LONG(NTAPI*)(HANDLE, LONG);
NtTerminateProcessFunction originalTerminateProcess = nullptr;

LONG NTAPI logTerminateProcess(HANDLE process, LONG status) noexcept
{
    // ExitProcess calls this with a null handle first to end other threads, then with the process handle.
    if (process == nullptr || process == GetCurrentProcess() ||
        GetProcessId(process) == GetCurrentProcessId()) {
        writeFormat(L"Process termination: status=0x%08lX handle=%p thread=%lu",
            static_cast<unsigned long>(status), process, GetCurrentThreadId());
        CONTEXT context{};
        RtlCaptureContext(&context);
        std::uint64_t frames[24]{};
        writeStack(frames, walkStack(context, frames, std::size(frames)));
    }
    return originalTerminateProcess(process, status);
}

}

void installCrashLog() noexcept
{
    AddVectoredExceptionHandler(1, &logException);
    void* target = reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtTerminateProcess"));
    const MH_STATUS initialization = MH_Initialize();
    if (target == nullptr ||
        (initialization != MH_OK && initialization != MH_ERROR_ALREADY_INITIALIZED) ||
        MH_CreateHook(target, reinterpret_cast<void*>(&logTerminateProcess),
            reinterpret_cast<void**>(&originalTerminateProcess)) != MH_OK ||
        MH_EnableHook(target) != MH_OK)
        write(L"Crash log: hooking NtTerminateProcess failed");
}

}
}
