#include "SaveProgress.hpp"
#include "Plugin.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <new>
#include <string>

namespace
{
const GUID ProgressDialogGuid = { 0x3d5b7a21, 0x4c8e, 0x47a2, { 0x91, 0x35, 0x62, 0x7a, 0x18, 0x4e, 0x9b, 0x50 } };

enum class SyncRequestType : unsigned long
{
    Progress = 0x47504850,
    ProgressUpdate = 0x47504855
};

struct SyncRequest
{
    SyncRequestType Type;
};

struct ProgressContext : SyncRequest
{
    HANDLE Dialog = INVALID_HANDLE_VALUE;
    std::function<bool()> Operation;
    std::atomic<bool> Finished{ false };
    std::atomic<bool> Result{ false };
    std::atomic<size_t> Current{ 0 };
    std::atomic<size_t> Total{ 0 };
    std::mutex TextMutex;
    std::wstring Item;

    ProgressContext()
    {
        Type = SyncRequestType::Progress;
    }
};

struct ProgressUpdateRequest : SyncRequest
{
    ProgressContext* Context = nullptr;
    ProgressUpdateRequest() { Type = SyncRequestType::ProgressUpdate; }
};

std::mutex ProgressContextMutex;
ProgressContext* ActiveProgressContext = nullptr;

intptr_t WINAPI ProgressDialogProc(HANDLE hDlg, intptr_t message, intptr_t param1, void* param2)
{
    if (message == DN_INITDIALOG)
        return TRUE;

    if (message == DN_CLOSE)
    {
        auto* context = reinterpret_cast<ProgressContext*>(GPluginInfo.SendDlgMessage(hDlg, DM_GETDLGDATA, 0, nullptr));
        if (!context || !context->Finished.load())
            return FALSE;
        return TRUE;
    }

    return GPluginInfo.DefDlgProc(hDlg, message, param1, param2);
}

DWORD WINAPI ProgressWorkerProc(LPVOID parameter)
{
    auto* context = static_cast<ProgressContext*>(parameter);
    context->Result = context->Operation();
    context->Finished = true;

    // Передаём завершение операции в главный поток Far Manager.
    GPluginInfo.AdvControl(&MainGuid, ACTL_SYNCHRO, 0, context);
    return 0;
}

HANDLE CreateProgressDialog(ProgressContext* context, const wchar_t* text)
{
    FarDialogItem items[] =
    {
        { DI_DOUBLEBOX, 0, 0, 58, 6, { 0 }, nullptr, nullptr, DIF_NONE, L"GitHub", 0, 0, { 0, 0 } },
        { DI_TEXT,      2, 1, 56, 1, { 0 }, nullptr, nullptr, DIF_CENTERTEXT, text, 0, 0, { 0, 0 } },
        { DI_TEXT,      2, 2, 56, 2, { 0 }, nullptr, nullptr, DIF_CENTERTEXT, L"Please wait...", 0, 0, { 0, 0 } },
        { DI_TEXT,      2, 3, 56, 3, { 0 }, nullptr, nullptr, DIF_CENTERTEXT, L"", 0, 0, { 0, 0 } },
        { DI_TEXT,      2, 4, 56, 4, { 0 }, nullptr, nullptr, DIF_CENTERTEXT, L"", 0, 0, { 0, 0 } }
    };

    const HANDLE dialog = GPluginInfo.DialogInit(
        &MainGuid,
        &ProgressDialogGuid,
        -1,
        -1,
        58,
        6,
        nullptr,
        items,
        std::size(items),
        0,
        FDLG_SMALLDIALOG,
        ProgressDialogProc,
        context);

    if (dialog != INVALID_HANDLE_VALUE)
        GPluginInfo.SendDlgMessage(dialog, DM_SETDLGDATA, 0, context);

    return dialog;
}

}

bool RunGitHubProgress(const wchar_t* text, const std::function<bool()>& operation)
{
    ProgressContext context;
    context.Operation = operation;
    {
        std::lock_guard<std::mutex> lock(ProgressContextMutex);
        ActiveProgressContext = &context;
    }
    const auto clearProgressContext = [&context]()
    {
        std::lock_guard<std::mutex> lock(ProgressContextMutex);
        if (ActiveProgressContext == &context)
            ActiveProgressContext = nullptr;
    };

    context.Dialog = CreateProgressDialog(&context, text);

    if (context.Dialog == INVALID_HANDLE_VALUE)
    {
        // No dialog: run normally without retaining a pointer to a stack context.
        clearProgressContext();
        return operation();
    }

    HANDLE thread = CreateThread(nullptr, 0, ProgressWorkerProc, &context, 0, nullptr);
    if (!thread)
    {
        context.Finished = true;
        GPluginInfo.SendDlgMessage(context.Dialog, DM_CLOSE, 0, nullptr);
        GPluginInfo.DialogFree(context.Dialog);
        clearProgressContext();
        return operation();
    }

    GPluginInfo.DialogRun(context.Dialog);
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    GPluginInfo.DialogFree(context.Dialog);
    clearProgressContext();
    return context.Result.load();
}

void UpdateGitHubProgress(size_t current, size_t total, const std::wstring& item)
{
    ProgressContext* context = nullptr;
    {
        std::lock_guard<std::mutex> lock(ProgressContextMutex);
        context = ActiveProgressContext;
    }
    if (!context) return;
    context->Current = current;
    context->Total = total;
    {
        std::lock_guard<std::mutex> lock(context->TextMutex);
        context->Item = item;
    }
    auto* request = new (std::nothrow) ProgressUpdateRequest();
    if (!request) return;
    request->Context = context;
    GPluginInfo.AdvControl(&MainGuid, ACTL_SYNCHRO, 0, request);
}

intptr_t WINAPI ProcessSynchroEventW(const ProcessSynchroEventInfo* info)
{
    if (!info || info->StructSize < sizeof(*info) || info->Event != SE_COMMONSYNCHRO || !info->Param)
        return 0;

    auto* request = static_cast<SyncRequest*>(info->Param);

    if (request->Type == SyncRequestType::ProgressUpdate)
    {
        auto* update = static_cast<ProgressUpdateRequest*>(request);
        auto* context = update->Context;
        delete update;
        if (!context || context->Dialog == INVALID_HANDLE_VALUE) return 0;

        const size_t current = context->Current.load();
        const size_t total = context->Total.load();
        const size_t percent = total ? (current * 100 / total) : 0;
        const size_t filled = total ? (percent * 30 / 100) : 0;
        std::wstring bar = std::wstring(filled, L'█') + std::wstring(30 - filled, L'░') + L" " + std::to_wstring(percent) + L"%";
        std::wstring item;
        {
            std::lock_guard<std::mutex> lock(context->TextMutex);
            item = context->Item;
        }
        std::wstring status = std::to_wstring(current) + L" / " + std::to_wstring(total);
        if (!item.empty()) status += L"  " + item;
        GPluginInfo.SendDlgMessage(context->Dialog, DM_SETTEXTPTR, 2, const_cast<wchar_t*>(status.c_str()));
        GPluginInfo.SendDlgMessage(context->Dialog, DM_SETTEXTPTR, 3, const_cast<wchar_t*>(bar.c_str()));
        return 0;
    }

    if (request->Type != SyncRequestType::Progress)
        return 0;

    auto* context = static_cast<ProgressContext*>(request);
    if (!context->Finished.load())
        return 0;

    if (context->Dialog != INVALID_HANDLE_VALUE)
        GPluginInfo.SendDlgMessage(context->Dialog, DM_CLOSE, 0, nullptr);

    return 0;
}

