#pragma once

#include "NativeSettings.h"
#include "BackgroundWorker.h"

// Select Japanese for ja UI cultures and English for all others.
inline const wchar_t* UiText(const wchar_t* japanese, const wchar_t* english,
    LANGID language = GetThreadUILanguage()) {
    return PRIMARYLANGID(language) == LANG_JAPANESE ? japanese : english;
}

inline const wchar_t* SettingsSaveError(DWORD error) {
    if (error == ERROR_REVISION_MISMATCH)
        return UiText(L"設定が他で変更されました。NativeTabBar を再起動してから変更をやり直してください。",
            L"Settings changed elsewhere. Restart NativeTabBar and apply your changes again.");
    return UiText(L"設定を保存できませんでした。", L"Could not save settings.");
}

inline bool ParseFontSize(std::wstring_view text, double& size) {
    double parsed = 0;
    if (!native_tabbar::ParseFontSizeNumber(text.data(), text.size(), parsed) || !native_tabbar::IsValidFontSize(parsed)) return false;
    size = parsed;
    return true;
}

inline int FontHeightPixels(double sizeDip, unsigned int dpi) {
    const double pixels = sizeDip * dpi / 96.0;
    const int whole = static_cast<int>(pixels);
    return -(whole + (pixels - whole >= 0.5 ? 1 : 0));
}

inline int CALLBACK AddFontFamily(const LOGFONTW* font, const TEXTMETRICW*, DWORD, LPARAM combo) {
    if (font->lfFaceName[0] != L'@' && SendMessageW(reinterpret_cast<HWND>(combo), CB_FINDSTRINGEXACT,
        static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(font->lfFaceName)) == CB_ERR)
        SendMessageW(reinterpret_cast<HWND>(combo), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(font->lfFaceName));
    return 1;
}

inline void UpdateSettingsPreview(HWND dialog) {
    wchar_t sizeText[32]{}, family[LF_FACESIZE]{};
    GetDlgItemTextW(dialog, IDC_FONT_SIZE, sizeText, ARRAYSIZE(sizeText));
    GetDlgItemTextW(dialog, IDC_FONT_FAMILY, family, ARRAYSIZE(family));
    double size = 0;
    if (!*family || !ParseFontSize(sizeText, size)) return;
    LOGFONTW font{};
    font.lfHeight = FontHeightPixels(size, GetDpiForWindow(dialog));
    font.lfWeight = IsDlgButtonChecked(dialog, IDC_FONT_BOLD) == BST_CHECKED ? FW_BOLD : FW_NORMAL;
    font.lfItalic = IsDlgButtonChecked(dialog, IDC_FONT_ITALIC) == BST_CHECKED ? TRUE : FALSE;
    if (!lstrcpynW(font.lfFaceName, family, LF_FACESIZE)) return;
    HFONT previewFont = CreateFontIndirectW(&font);
    if (!previewFont) return;
    HWND preview = GetDlgItem(dialog, IDC_FONT_PREVIEW);
    HFONT previous = reinterpret_cast<HFONT>(GetPropW(dialog, L"NativeTabBar.PreviewFont"));
    if (!SetPropW(dialog, L"NativeTabBar.PreviewFont", previewFont)) {
        DeleteObject(previewFont);
        return;
    }
    SendMessageW(preview, WM_SETFONT, reinterpret_cast<WPARAM>(previewFont), TRUE);
    if (previous) DeleteObject(previous);
}

inline void StepSettingsFontSize(HWND dialog, int steps) {
    wchar_t text[32]{};
    GetDlgItemTextW(dialog, IDC_FONT_SIZE, text, ARRAYSIZE(text));
    double size = 0;
    if (!ParseFontSize(text, size)) return;
    size = max(8.0, min(32.0, size + steps));
    native_tabbar::FormatFontSize(size, native_tabbar::FontSizeFormat::Display, text);
    SetDlgItemTextW(dialog, IDC_FONT_SIZE, text);
}

inline LRESULT CALLBACK FontSizeWheelProc(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam, UINT_PTR subclassId, DWORD_PTR) {
    if (message == WM_MOUSEWHEEL)
        return SendMessageW(GetParent(window), message, wParam, lParam);
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, FontSizeWheelProc, subclassId);
    return DefSubclassProc(window, message, wParam, lParam);
}

struct SettingsWriteResult {
    native_tabbar::NativeSettings settings;
    DWORD error;
};

using SettingsWriteJob = native_tabbar::BackgroundJob<SettingsWriteResult>;

inline DWORD StartSettingsWrite(SettingsWriteJob& job, native_tabbar::NativeSettings proposed) {
    return job.tryStart([proposed = std::move(proposed)]() mutable noexcept -> SettingsWriteResult {
        const bool saved = proposed.Save();
        const DWORD error = saved ? ERROR_SUCCESS : GetLastError();
        return {std::move(proposed), !saved && !error ? ERROR_WRITE_FAULT : error};
    });
}

struct SettingsDialogState {
    native_tabbar::NativeSettings& settings;
    SettingsWriteJob write;
};

inline INT_PTR CALLBACK SettingsDialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto* settings = &reinterpret_cast<SettingsDialogState*>(lParam)->settings;
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        SetWindowTextW(dialog, UiText(L"NativeTabBar の設定", L"NativeTabBar Settings"));
        SetDlgItemTextW(dialog, IDC_PREVIEW_LABEL, UiText(L"表示例", L"Preview"));
        SetDlgItemTextW(dialog, IDC_FONT_PREVIEW, UiText(L"ドキュメント  ABC abc 123", L"Documents  ABC abc 123"));
        SetDlgItemTextW(dialog, IDC_FONT_LABEL, UiText(L"フォント", L"Font"));
        SetDlgItemTextW(dialog, IDC_SIZE_LABEL, UiText(L"サイズ (DIP)", L"Size (DIP)"));
        SetDlgItemTextW(dialog, IDC_FONT_BOLD, UiText(L"太字", L"Bold"));
        SetDlgItemTextW(dialog, IDC_FONT_ITALIC, UiText(L"斜体", L"Italic"));
        SetDlgItemTextW(dialog, IDOK, UiText(L"保存", L"Save"));
        SetDlgItemTextW(dialog, IDCANCEL, UiText(L"キャンセル", L"Cancel"));
        HWND combo = GetDlgItem(dialog, IDC_FONT_FAMILY);
        HDC dc = GetDC(dialog);
        LOGFONTW font{}; font.lfCharSet = DEFAULT_CHARSET;
        if (dc) { EnumFontFamiliesExW(dc, &font, AddFontFamily, reinterpret_cast<LPARAM>(combo), 0); ReleaseDC(dialog, dc); }
        LRESULT index = SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(settings->FontFamily().data()));
        if (index == CB_ERR) index = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(settings->FontFamily().data()));
        SendMessageW(combo, CB_SETCURSEL, index, 0);
        wchar_t size[32]{};
        native_tabbar::FormatFontSize(settings->fontSize, native_tabbar::FontSizeFormat::Display, size);
        SetDlgItemTextW(dialog, IDC_FONT_SIZE, size);
        SendDlgItemMessageW(dialog, IDC_FONT_SIZE, EM_SETLIMITTEXT, 20, 0);
        CheckDlgButton(dialog, IDC_FONT_BOLD, settings->bold ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dialog, IDC_FONT_ITALIC, settings->italic ? BST_CHECKED : BST_UNCHECKED);
        UpdateSettingsPreview(dialog);
        for (int control : { IDC_FONT_SIZE, IDC_SIZE_INCREASE, IDC_SIZE_DECREASE })
            SetWindowSubclass(GetDlgItem(dialog, control), FontSizeWheelProc, 1, 0);
        return TRUE;
    }
    auto* state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (state && state->write.valid()) {
        if (message == WM_TIMER && wParam == 1 && state->write.ready()) {
            KillTimer(dialog, 1);
            auto result = state->write.take();
            EnableWindow(dialog, TRUE);
            if (result && result->error == ERROR_SUCCESS) {
                state->settings = std::move(result->settings);
                EndDialog(dialog, IDOK);
            } else {
                MessageBoxW(dialog, SettingsSaveError(result ? result->error : ERROR_WRITE_FAULT),
                    L"NativeTabBar", MB_OK | MB_ICONWARNING);
            }
            return TRUE;
        }
        if (message == WM_CLOSE || message == WM_COMMAND || message == WM_MOUSEWHEEL) return TRUE;
    }
    if (message == WM_MOUSEWHEEL) {
        const POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        RECT sizeRect{}, buttonRect{};
        GetWindowRect(GetDlgItem(dialog, IDC_FONT_SIZE), &sizeRect);
        GetWindowRect(GetDlgItem(dialog, IDC_SIZE_DECREASE), &buttonRect);
        UnionRect(&sizeRect, &sizeRect, &buttonRect);
        if (!PtInRect(&sizeRect, point)) {
            RemovePropW(dialog, L"NativeTabBar.SizeWheelDelta");
            return FALSE;
        }
        int delta = static_cast<int>(reinterpret_cast<INT_PTR>(GetPropW(dialog, L"NativeTabBar.SizeWheelDelta")));
        delta += GET_WHEEL_DELTA_WPARAM(wParam);
        SetPropW(dialog, L"NativeTabBar.SizeWheelDelta", reinterpret_cast<HANDLE>(static_cast<INT_PTR>(delta % WHEEL_DELTA)));
        if (delta / WHEEL_DELTA != 0) StepSettingsFontSize(dialog, delta / WHEEL_DELTA);
        return TRUE;
    }
    if (message == WM_DESTROY) {
        RemovePropW(dialog, L"NativeTabBar.SizeWheelDelta");
        HFONT font = reinterpret_cast<HFONT>(RemovePropW(dialog, L"NativeTabBar.PreviewFont"));
        if (font) {
            SendDlgItemMessageW(dialog, IDC_FONT_PREVIEW, WM_SETFONT, 0, FALSE);
            DeleteObject(font);
        }
    }
    if (message == WM_COMMAND) {
        const WORD control = LOWORD(wParam);
        const WORD notification = HIWORD(wParam);
        if ((control == IDC_SIZE_INCREASE || control == IDC_SIZE_DECREASE) && notification == BN_CLICKED) {
            StepSettingsFontSize(dialog, control == IDC_SIZE_INCREASE ? 1 : -1);
            return TRUE;
        }
        if ((control == IDC_FONT_FAMILY && notification == CBN_SELCHANGE) ||
            (control == IDC_FONT_SIZE && notification == EN_CHANGE) ||
            ((control == IDC_FONT_BOLD || control == IDC_FONT_ITALIC) && notification == BN_CLICKED)) {
            UpdateSettingsPreview(dialog);
            return TRUE;
        }
        if (LOWORD(wParam) == IDCANCEL) { EndDialog(dialog, IDCANCEL); return TRUE; }
        if (LOWORD(wParam) == IDOK) {
            if (!state) return TRUE;
            auto* settings = &state->settings;
            auto proposed = *settings;
            wchar_t size[32]{}, family[LF_FACESIZE]{};
            GetDlgItemTextW(dialog, IDC_FONT_SIZE, size, ARRAYSIZE(size));
            GetDlgItemTextW(dialog, IDC_FONT_FAMILY, family, ARRAYSIZE(family));
            wchar_t originalSize[32]{};
            native_tabbar::FormatFontSize(settings->fontSize, native_tabbar::FontSizeFormat::Display, originalSize);
            if (!*family || (std::wstring_view(size) != originalSize && !ParseFontSize(size, proposed.fontSize))) {
                MessageBoxW(dialog, UiText(L"フォントを選び、サイズを8～32で入力してください。", L"Select a font and enter a size from 8 to 32."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            const HWND combo = GetDlgItem(dialog, IDC_FONT_FAMILY);
            const LRESULT original = SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                reinterpret_cast<LPARAM>(settings->FontFamily().data()));
            if (SendMessageW(combo, CB_GETCURSEL, 0, 0) != original && !proposed.SetFontFamily(family)) {
                MessageBoxW(dialog, SettingsSaveError(GetLastError()), L"NativeTabBar", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            proposed.bold = IsDlgButtonChecked(dialog, IDC_FONT_BOLD) == BST_CHECKED;
            proposed.italic = IsDlgButtonChecked(dialog, IDC_FONT_ITALIC) == BST_CHECKED;
            if (!SetTimer(dialog, 1, 50, nullptr)) {
                MessageBoxW(dialog, SettingsSaveError(GetLastError()), L"NativeTabBar", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            const DWORD error = StartSettingsWrite(state->write, std::move(proposed));
            if (error != ERROR_SUCCESS) {
                KillTimer(dialog, 1);
                MessageBoxW(dialog, SettingsSaveError(error), L"NativeTabBar", MB_OK | MB_ICONWARNING);
            } else EnableWindow(dialog, FALSE);
            return TRUE;
        }
    }
    return FALSE;
}

inline bool ShowSettingsDialog(HWND owner, native_tabbar::NativeSettings& settings) {
    SettingsDialogState state{settings};
    const INT_PTR result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_SETTINGS), owner,
        SettingsDialogProc, reinterpret_cast<LPARAM>(&state));
    if (result == -1) MessageBoxW(owner, UiText(L"設定画面を開けませんでした。", L"Could not open settings."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
    return result == IDOK;
}
