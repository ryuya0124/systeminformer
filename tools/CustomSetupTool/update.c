/*
 * Copyright (c) 2022 Winsider Seminars & Solutions, Inc.  All rights reserved.
 *
 * This file is part of System Informer.
 *
 * Authors:
 *
 *     dmex
 *
 */

#include "setup.h"

/**
 * Updates an existing System Informer installation.
 *
 * \param Context The setup context.
 * \return Successful or errant status.
 */
_Function_class_(USER_THREAD_START_ROUTINE)
NTSTATUS CALLBACK SetupUpdateBuild(
    _In_ PVOID Context
    )
{
    PPH_SETUP_CONTEXT context = (PPH_SETUP_CONTEXT)Context;
    NTSTATUS status;
    BOOLEAN lockCreated = FALSE;

    context->SetupProgressActive = TRUE;
    context->LastStatus = STATUS_SUCCESS; // clear any error from a previous attempt (Retry)

#if !defined(PH_BUILD_API)
    SetupSetProgressText(context, PhTranslate(L"Downloading update..."), NULL);

    if (!NT_SUCCESS(status = SetupDownloadBuildZip(context)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }
#endif

    //
    // Create the target update folder.
    //

    SetupSetProgressMarquee(context, TRUE);
    SetupSetProgressText(context, PhTranslate(L"Preparing the update directory..."), NULL);

    if (!NT_SUCCESS(status = PhCreateDirectoryWin32(&context->SetupInstallPath->sr)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }

    //
    // Roll back a previous interrupted update, then create the update lock. The lock stays until
    // the update completes (or is rolled back) so a half-updated install can be detected.
    //

    SetupRecoverIncompleteUpdate(context);

    if (!NT_SUCCESS(status = SetupCreateUpdateLock(context)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }

    lockCreated = TRUE;

    //
    // Stop the application.
    //

    SetupSetProgressText(context, PhTranslate(L"Stopping System Informer..."), NULL);

    if (!NT_SUCCESS(status = SetupShutdownApplication(context)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }

    //
    // Stop the kernel driver.
    //

    SetupSetProgressText(context, PhTranslate(L"Stopping the kernel driver..."), NULL);

    if (!NT_SUCCESS(status = SetupUninstallDriver(context)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }

    //
    // Create the uninstaller.
    //

    SetupSetProgressText(context, PhTranslate(L"Updating the uninstaller..."), NULL);

    if (!NT_SUCCESS(status = SetupCreateUninstallFile(context)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }

    //
    // Extract the updated files.
    //

    SetupSetProgressText(context, PhTranslate(L"Extracting updated files..."), NULL);

    //
    // Keep the backups until the whole update succeeded so a later failure can still roll back.
    //

    context->SetupDeferFinalize = TRUE;

    //
    // Extract the update into the target directory.
    //

    if (!NT_SUCCESS(status = SetupExtractBuild(context)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }

    //
    // Upgrade the settings file.
    //

    SetupSetProgressText(context, PhTranslate(L"Updating settings..."), NULL);
    SetupUpgradeSettingsFile();

    //
    // Convert the settings file.
    //

    SetupSetProgressText(context, PhTranslate(L"Converting settings..."), NULL);
    SetupConvertSettingsFile();

    //
    // Create the ARP uninstall config.
    //

    SetupSetProgressText(context, PhTranslate(L"Updating uninstall registration..."), NULL);
    if (!NT_SUCCESS(status = SetupCreateUninstallKey(Context)))
    {
        context->LastStatus = status;
        goto CleanupExit;
    }

    SetupDeleteAppCompatFlagsLayersEntry();

    //
    // Create Windows Error Reporting config.
    //

    SetupSetProgressText(context, PhTranslate(L"Updating LocalDumps configuration..."), NULL);
    SetupCreateLocalDumpsKey();

    //
    // Create the application path config.
    //

    SetupSetProgressText(context, PhTranslate(L"Updating Windows integration..."), NULL);
    SetupCreateWindowsOptions(Context);

    //
    // Repair the startup entry.
    //
    // An entry written for a previous installation directory starts an executable that is no
    // longer the installed one.

    SetupRepairAutoRunEntry(Context);

    // An automatic update retains the installation default. Only an explicit
    // installer choice replaces it, after all fallible update steps succeeded.
    if (context->SetupLanguageExplicit &&
        !PhSaveInstallUILanguage(PhGetString(context->SetupInstallPath), context->SetupLanguage))
    {
        context->LastStatus = STATUS_UNSUCCESSFUL;
        goto CleanupExit;
    }

    //
    // The update succeeded: remove the backups, then the lock (last).
    //

    SetupFinalizeStagedFiles(context);
    SetupDeleteUpdateLock(context);

    //
    // Show the update success page.
    //

    SetupSetProgressText(context, PhTranslate(L"Update complete."), NULL);
    SetupSetProgressValue(context, 100);
    context->SetupProgressActive = FALSE;
    SetupDeleteBuildZip(context);
    PostMessage(context->DialogHandle, SETUP_SHOWUPDATEFINAL, 0, 0);
    return STATUS_SUCCESS;

CleanupExit:

    //
    // Restore the previous version. The lock is removed only after the rollback.
    //

    SetupRollbackStagedFiles(context);

    if (lockCreated)
        SetupDeleteUpdateLock(context);

    SetupSetProgressText(context, PhTranslate(L"Update failed."), NULL);
    context->SetupProgressActive = FALSE;
    SetupDeleteBuildZip(context);
    PostMessage(context->DialogHandle, SETUP_SHOWUPDATEERROR, 0, 0);
    return context->LastStatus;
}

/**
 * Callback for the update progress task dialog.
 *
 * \param hwndDlg The task dialog window handle.
 * \param uMsg The notification message.
 * \param wParam Additional message information.
 * \param lParam Additional message information.
 * \param dwRefData The setup context.
 * \return S_OK to continue, otherwise an HRESULT value.
 */
HRESULT CALLBACK SetupUpdatingTaskDialogCallbackProc(
    _In_ HWND hwndDlg,
    _In_ UINT uMsg,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam,
    _In_ LONG_PTR dwRefData
    )
{
    PPH_SETUP_CONTEXT context = (PPH_SETUP_CONTEXT)dwRefData;

    switch (uMsg)
    {
    case TDN_NAVIGATED:
        {
            SetupApplyDarkModeToPage(hwndDlg);
            SetupSetProgressMarquee(context, TRUE);

            PhCreateThread2(SetupUpdateBuild, context);
        }
        break;
    }

    return S_OK;
}

/**
 * Callback for the update completed task dialog.
 *
 * \param hwndDlg The task dialog window handle.
 * \param uMsg The notification message.
 * \param wParam Additional message information.
 * \param lParam Additional message information.
 * \param dwRefData The setup context.
 * \return S_OK to continue, otherwise an HRESULT value.
 */
HRESULT CALLBACK SetupCompletedTaskDialogCallbackProc(
    _In_ HWND hwndDlg,
    _In_ UINT uMsg,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam,
    _In_ LONG_PTR dwRefData
)
{
    PPH_SETUP_CONTEXT context = (PPH_SETUP_CONTEXT)dwRefData;
    NTSTATUS status;

    switch (uMsg)
    {
    case TDN_NAVIGATED:
        {
            SetupApplyDarkModeToPage(hwndDlg);

            //
            // Launch System Informer and close the setup. If the launch fails, show the
            // error page (with Retry) instead of reporting success.
            //

            status = SetupExecuteApplication(context);

            if (NT_SUCCESS(status))
            {
                PostMessage(hwndDlg, TDM_CLICK_BUTTON, IDCLOSE, 0);
            }
            else
            {
                context->LastStatus = status;
                PostMessage(hwndDlg, SETUP_SHOWUPDATEERROR, 0, 0);
            }
        }
        break;
    case TDN_BUTTON_CLICKED:
        break;
    }

    return S_OK;
}

/**
 * Callback for the update error task dialog.
 *
 * \param hwndDlg The task dialog window handle.
 * \param uMsg The notification message.
 * \param wParam Additional message information.
 * \param lParam Additional message information.
 * \param dwRefData The setup context.
 * \return S_OK to continue, otherwise an HRESULT value.
 */
HRESULT CALLBACK SetupErrorTaskDialogCallbackProc(
    _In_ HWND hwndDlg,
    _In_ UINT uMsg,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam,
    _In_ LONG_PTR dwRefData
    )
{
    PPH_SETUP_CONTEXT context = (PPH_SETUP_CONTEXT)dwRefData;

    switch (uMsg)
    {
    case TDN_NAVIGATED:
        SetupApplyDarkModeToPage(hwndDlg);
        break;
    case TDN_BUTTON_CLICKED:
        {
            if ((INT)wParam == IDYES)
            {
                ShowUpdatePageDialog(context);
                return S_FALSE;
            }

            //
            // The user closed the error page: the failed update was rolled back, so start the
            // restored previous version.
            //

            SetupExecuteApplication(context);
        }
        break;
    }

    return S_OK;
}

/**
 * Shows the update progress page.
 *
 * \param Context The setup context.
 */
VOID ShowUpdatePageDialog(
    _In_ PPH_SETUP_CONTEXT Context
    )
{
    TASKDIALOGCONFIG config;

    memset(&config, 0, sizeof(TASKDIALOGCONFIG));
    config.cbSize = sizeof(TASKDIALOGCONFIG);
    config.dwFlags = TDF_USE_HICON_MAIN | TDF_ALLOW_DIALOG_CANCELLATION | TDF_CAN_BE_MINIMIZED | TDF_SHOW_MARQUEE_PROGRESS_BAR;
    if (SetupIsLanguageRightToLeft())
        config.dwFlags |= TDF_RTL_LAYOUT;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.hMainIcon = Context->IconLargeHandle;
    config.pfCallback = SetupUpdatingTaskDialogCallbackProc;
    config.lpCallbackData = (LONG_PTR)Context;

    config.cxWidth = 200;
    config.pszWindowTitle = PhTranslate(L"System Informer Setup");
    config.pszMainInstruction = PhaFormatString(
        PhTranslate(L"Updating to version %lu.%lu.%lu.%lu..."),
        PHAPP_VERSION_MAJOR,
        PHAPP_VERSION_MINOR,
        PHAPP_VERSION_BUILD,
        PHAPP_VERSION_REVISION
        )->Buffer;
    config.pszContent = L" ";

    PhTaskDialogNavigatePage(Context->DialogHandle, &config);
}

/**
 * Shows the update completed page.
 *
 * \param Context The setup context.
 */
VOID ShowUpdateCompletedPageDialog(
    _In_ PPH_SETUP_CONTEXT Context
    )
{
    TASKDIALOGCONFIG config;

    memset(&config, 0, sizeof(TASKDIALOGCONFIG));
    config.cbSize = sizeof(TASKDIALOGCONFIG);
    config.dwFlags = TDF_USE_HICON_MAIN | TDF_ALLOW_DIALOG_CANCELLATION | TDF_CAN_BE_MINIMIZED;
    if (SetupIsLanguageRightToLeft())
        config.dwFlags |= TDF_RTL_LAYOUT;
    config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    config.hMainIcon = Context->IconLargeHandle;
    config.pfCallback = SetupCompletedTaskDialogCallbackProc;
    config.lpCallbackData = (LONG_PTR)Context;

    config.cxWidth = 200;
    config.pszWindowTitle = PhTranslate(L"System Informer Setup");
    config.pszMainInstruction = PhTranslate(L"Update complete.");
    config.pszContent = PhTranslate(L"Select Close to exit.");

    PhTaskDialogNavigatePage(Context->DialogHandle, &config);
}

/**
 * Shows the update error page.
 *
 * \param Context The setup context.
 */
VOID ShowUpdateErrorPageDialog(
    _In_ PPH_SETUP_CONTEXT Context
    )
{
    TASKDIALOG_BUTTON TaskDialogButtonArray[] =
    {
        { IDYES, PhTranslate(L"Retry") },
        { IDCLOSE, PhTranslate(L"Close") },
    };
    TASKDIALOGCONFIG config;

    memset(&config, 0, sizeof(TASKDIALOGCONFIG));
    config.cbSize = sizeof(TASKDIALOGCONFIG);
    config.dwFlags = TDF_USE_HICON_MAIN | TDF_ALLOW_DIALOG_CANCELLATION | TDF_CAN_BE_MINIMIZED;
    if (SetupIsLanguageRightToLeft())
        config.dwFlags |= TDF_RTL_LAYOUT;
    //config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    config.hMainIcon = Context->IconLargeHandle;
    config.pfCallback = SetupErrorTaskDialogCallbackProc;
    config.lpCallbackData = (LONG_PTR)Context;
    config.pButtons = TaskDialogButtonArray;
    config.cButtons = ARRAYSIZE(TaskDialogButtonArray);
    config.cxWidth = 200;
    config.pszWindowTitle = PhTranslate(L"System Informer Setup");
    config.pszMainInstruction = PhTranslate(L"Error updating to the latest version.");

    if (Context->LastStatus)
    {
        PPH_STRING errorString;

        if (errorString = PhGetStatusMessage(Context->LastStatus, 0))
            config.pszContent = PhGetString(errorString);
    }

    PhTaskDialogNavigatePage(Context->DialogHandle, &config);
}
