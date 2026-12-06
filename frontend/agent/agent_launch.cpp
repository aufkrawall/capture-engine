// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_launch.h"

#include <utility>

namespace ce::frontend::agent {
namespace {

// A short, stable sentence for the Windows code behind a refused start. The page shows it, so the code is always
// appended: "access denied" and "not a program Windows can start" need different actions from the person reading it.
std::string StartSentence(DWORD code) {
    std::string sentence = "The program could not be started";
    switch (code) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            sentence += ": it disappeared before it could be started.";
            break;
        case ERROR_ACCESS_DENIED:
            sentence += ": Windows denied starting it.";
            break;
        case ERROR_SHARING_VIOLATION:
            sentence += ": another program is using it.";
            break;
        case ERROR_BAD_EXE_FORMAT:
            sentence += ": it is not a program Windows can start.";
            break;
        case ERROR_EXE_MACHINE_TYPE_MISMATCH:
            sentence += ": it was built for another kind of processor.";
            break;
        case ERROR_INVALID_PARAMETER:
            sentence += ": its command line names no program.";
            break;
        default:
            sentence += ".";
            break;
    }
    return sentence + " (Win32 " + std::to_string(code) + ")";
}

bool HasArguments(const AgentFrame& request, size_t fields, size_t strings) {
    return request.fields.size() >= fields && request.strings.size() >= strings;
}

// The quoted spelling of an admitted path: a Windows path cannot contain a double quote, so the pair needs no
// escaping and the program arrives at CreateProcessW as exactly one argument.
std::wstring Quoted(const std::wstring& program) {
    std::wstring quoted;
    quoted.reserve(program.size() + 2);
    quoted.push_back(L'"');
    quoted.append(program);
    quoted.push_back(L'"');
    return quoted;
}

// The folder a program lives in. A program at a drive root is "C:\" and not "C:", which would be a drive-relative
// working directory and name no folder at all.
std::wstring ProgramFolder(const std::wstring& program) {
    const size_t separator = program.rfind(L'\\');
    if (separator == std::wstring::npos)
        return {};
    return program.substr(0, separator == 2 ? 3 : separator);
}

// True when two spellings name one path by the rule Windows compares paths with, which ignores case. Both are full
// paths the kernel reported, so there is nothing else to normalize; a difference in any other character is a real
// difference and is what the launch logs.
bool SamePath(const std::wstring& left, const std::wstring& right) {
    if (left.size() != right.size())
        return false;
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

// The image path Windows reports for `process`, or empty when it cannot be asked. The buffer is the widest path Windows
// addresses, so no growth loop is needed, and "cannot ask" is answered as no observation rather than as a reason to
// fail a launch that already happened.
std::wstring ImageOfProcess(HANDLE process) {
    wchar_t image[32768];
    DWORD units = static_cast<DWORD>(sizeof(image) / sizeof(image[0]));
    if (!QueryFullProcessImageNameW(process, 0, image, &units))
        return {};
    return std::wstring(image, units);
}

// CreateProcessW as this process's own user. bInheritHandles is FALSE, so the agent's pipe and every other handle
// this process holds stay out of the game; the identifier is the whole answer, and both handles are closed at once
// because the agent neither owns the program nor waits for it. Before they are closed, the created process is asked
// which image it runs: the admission answered a path and the kernel resolved it again here, so this is the one place
// that can tell whether the admitted path and the running program are still the same thing.
bool StartAsThisUser(AgentLaunchPlan& plan, uint32_t& process_id, std::string& why) {
    // CreateProcessW may write into the command line buffer, so it is a mutable copy of the plan's text.
    std::vector<wchar_t> command_line(plan.command_line.begin(), plan.command_line.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process = {};
    const LPCWSTR working_directory = plan.working_directory.empty() ? nullptr : plan.working_directory.c_str();
    if (!CreateProcessW(plan.program.c_str(), command_line.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        working_directory, &startup, &process)) {
        why = StartSentence(GetLastError());
        return false;
    }
    process_id = process.dwProcessId;
    plan.observed_image = ImageOfProcess(process.hProcess);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

}  // namespace

AgentLaunchOptions AgentLaunchDefaults() {
    AgentLaunchOptions options;
    options.start = StartAsThisUser;
    return options;
}

bool SplitLaunchCommandLine(std::wstring_view command_line, std::wstring_view& program,
                            std::wstring_view& arguments) {
    program = std::wstring_view();
    arguments = std::wstring_view();
    size_t start = 0;
    while (start < command_line.size() && command_line[start] == L' ')
        ++start;
    if (start == command_line.size())
        return false;
    if (command_line[start] == L'"') {
        const size_t close = command_line.find(L'"', start + 1);
        if (close == std::wstring_view::npos)
            return false;
        program = command_line.substr(start + 1, close - start - 1);
        // An empty pair names no program, the same way an absent line does in the settings loader.
        if (program.empty())
            return false;
        start = close + 1;
    } else {
        const size_t space = command_line.find(L' ', start);
        program = command_line.substr(start, space == std::wstring_view::npos ? std::wstring_view::npos : space - start);
        if (program.empty())
            return false;
        start = space == std::wstring_view::npos ? command_line.size() : space;
    }
    // The arguments travel exactly as the page spelled them: leading blanks are dropped, nothing else is touched, so
    // a switch that means the same with or without its quoting reaches the game as the profile wrote it.
    while (start < command_line.size() && command_line[start] == L' ')
        ++start;
    arguments = command_line.substr(start);
    return true;
}

AgentLaunch::AgentLaunch(AgentLaunchOptions options) : options_(std::move(options)) {}

void AgentLaunch::Install(AgentService& service) {
    service.SetHandler(AgentOp::Launch, [this](const AgentFrame& request) { return Launch(request); });
}

AgentFrame AgentLaunch::Reply(const AgentFrame& request, std::vector<int64_t> fields,
                              std::vector<std::string> strings) const {
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

void AgentLaunch::LogRefusal(const AgentFrame& request, const char* reason, DWORD win32) {
    if (!options_.log)
        return;
    const std::string op = AgentOpName(static_cast<uint16_t>(request.op));
    std::string value(reason);
    if (win32 != 0)
        value += " (Win32 " + std::to_string(win32) + ")";
    // Monotonic milliseconds since boot, the one clock property the gate needs; without a reading its elapsed time is
    // always zero and a refused op would log once per reason for the whole session.
    const auto verdict = refusal_gate_.Observe(op + "/" + reason, value, static_cast<int64_t>(GetTickCount64()));
    if (!verdict)
        return;
    options_.log(1, "op " + op + " refused: " + value + ::ce::frontend::SuppressedNote(verdict.suppressed));
}

AgentFrame AgentLaunch::Refuse(const AgentFrame& request, const AgentPathAnswer& answer) {
    std::string sentence = AgentPathRefusalSentence(answer.refusal);
    if (answer.win32 != 0)
        sentence += " (Win32 " + std::to_string(answer.win32) + ")";
    LogRefusal(request, AgentPathRefusalName(answer.refusal), answer.win32);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentLaunch::Refuse(const AgentFrame& request, const char* reason, std::string sentence) {
    LogRefusal(request, reason, 0);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentLaunch::Launch(const AgentFrame& request) {
    if (!HasArguments(request, 1, 1))
        return Refuse(request, "shape", "The request did not carry the program this operation needs.");
    // There are no launch flags in this build, and an op that quietly ignored one would be answering a request it did
    // not perform - a URI launch in particular would become a program launch.
    if (request.fields[0] != kLaunchFlagsProgram)
        return Refuse(request, "flags", "This build has no launch flags; 0 is the only value it performs.");
    std::wstring command_line;
    if (!Utf8ToWide(request.strings[0], command_line) || command_line.empty())
        return Refuse(request, "no_program", "The request names no program to start.");
    std::wstring_view program;
    std::wstring_view arguments;
    if (!SplitLaunchCommandLine(command_line, program, arguments)) {
        return Refuse(request, "bad_command_line",
                      "The command line names no program: a quoted path must be closed and hold at least one character.");
    }
    AgentPathAnswer answer = ResolveLaunchTarget(program);
    if (!answer.ok())
        return Refuse(request, answer);
    if (!options_.start)
        return Refuse(request, "no_start", "This build cannot start a program.");
    // The path admission answered is the one this launch asks the kernel for, and the handle it was admitted through
    // is closed first: the program is started, not read, and holding a handle to it while the kernel maps it would only
    // add a reason for Windows to refuse. The kernel resolves that path again in CreateProcessW, which is why the
    // start step reports the image the created process actually has.
    AgentLaunchPlan plan;
    plan.program = answer.canonical;
    plan.command_line = Quoted(plan.program);
    if (!arguments.empty()) {
        plan.command_line.push_back(L' ');
        plan.command_line.append(arguments);
    }
    plan.working_directory = ProgramFolder(plan.program);
    answer.handle.Reset();
    uint32_t process_id = 0;
    std::string why;
    if (!options_.start(plan, process_id, why)) {
        if (why.empty())
            why = "The program could not be started as the desktop user.";
        return Refuse(request, "create", std::move(why));
    }
    // One line per launch, written before anything else can fail, carrying the identifier the reply carries and no
    // path: a program's path is the person's own folder layout, and the caller already knows what it asked for. A line
    // written after the reply is put together would be missing exactly when a launch needs explaining - and the
    // program is running whatever happens next.
    if (options_.log)
        options_.log(0, "launched pid " + std::to_string(process_id));
    // The process is running, so an image that is not the admitted path is a note and never a refusal: admission
    // answered a path, and the kernel resolved that path once more when the process was created.
    if (!plan.observed_image.empty() && !SamePath(plan.observed_image, plan.program) && options_.log)
        options_.log(1, "launched pid " + std::to_string(process_id) +
                            " runs an image that is not the path admission answered");
    std::string started;
    if (!WideToUtf8(plan.program, started)) {
        // A refusal here would say nothing was started while the program runs, so the reply keeps the identifier that
        // was just logged and leaves the path out: the Launch row's one string may be empty for exactly this case.
        if (options_.log)
            options_.log(1, "launched pid " + std::to_string(process_id) + " has no path this build can describe");
        return Reply(request, {static_cast<int64_t>(process_id)}, {std::string()});
    }
    return Reply(request, {static_cast<int64_t>(process_id)}, {std::move(started)});
}

}  // namespace ce::frontend::agent
