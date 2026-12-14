#include "viewer_ipc.h"
#include "api_json.h"

static void idd_display_settings_path(const wchar_t *vhdx_path, wchar_t *out, size_t out_chars)
{
    wchar_t dir[MAX_PATH];
    const wchar_t *last_slash;
    wcscpy_s(dir, MAX_PATH, vhdx_path);
    last_slash = wcsrchr(dir, L'\\');
    if (last_slash) dir[last_slash - dir] = L'\0';
    swprintf_s(out, out_chars, L"%s\\display_settings.json", dir);
}

BOOL viewer_save_settings(const wchar_t *anchor,BOOL hotkeys,BOOL clipboard,BOOL compression)
{
    wchar_t path[MAX_PATH];
    wchar_t temporary[MAX_PATH];
    FILE *f;
    BOOL ok;
    if (!anchor[0]) return FALSE;
    idd_display_settings_path(anchor, path, MAX_PATH);
    if (swprintf_s(temporary, MAX_PATH, L"%s.tmp", path) < 0) return FALSE;
    if (_wfopen_s(&f, temporary, L"w") != 0 || !f) return FALSE;
    ok = fprintf(f, "{\"transmitKeyboardHotkeys\":%d,\"shareClipboard\":%d,\"losslessCompression\":%d}\n",
                 hotkeys ? 1 : 0, clipboard ? 1 : 0,
                 compression ? 1 : 0) > 0;
    if (fclose(f) != 0) ok = FALSE;
    if (ok && MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return TRUE;
    DeleteFileW(temporary);
    return FALSE;
}

UINT viewer_load_settings(const wchar_t *anchor)
{
    wchar_t path[MAX_PATH];
    FILE *f;
    wchar_t buf[512];
    size_t length;
    int value;

    BOOL hotkeys = FALSE;
    BOOL clipboard = TRUE;
    BOOL compression = FALSE;
    if (!anchor[0]) return 2;
    idd_display_settings_path(anchor, path, MAX_PATH);

    if (_wfopen_s(&f, path, L"rt, ccs=UTF-8") != 0 || !f) {
        viewer_save_settings(anchor,hotkeys,clipboard,compression);
        return 2;
    }
    length = fread(buf, sizeof(wchar_t), ARRAYSIZE(buf) - 1, f);
    buf[length] = L'\0';
    if (!ferror(f) && feof(f)) {
        if (api_json_get_bool(buf, L"transmitKeyboardHotkeys", &value) ||
            api_json_get_int(buf, L"transmitKeyboardHotkeys", &value))
            hotkeys = value != 0;
        if (api_json_get_bool(buf, L"shareClipboard", &value) ||
            api_json_get_int(buf, L"shareClipboard", &value))
            clipboard = value != 0;
        if (api_json_get_bool(buf, L"losslessCompression", &value) ||
            api_json_get_int(buf, L"losslessCompression", &value))
            compression = value != 0;
    }
    fclose(f);
    return (hotkeys?1u:0u) | (clipboard?2u:0u) | (compression?4u:0u);
}
