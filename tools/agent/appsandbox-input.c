/*
 * appsandbox-input.exe — Console-session input injector for AppSandbox.
 *
 * Runs in the interactive console session (Session 1+), spawned by the agent
 * service via CreateProcessAsUser. Receives InputPacket messages from the host
 * over the AppSandbox transport (asb_transport, ASB_CH_INPUT: AF_HYPERV on a
 * Windows host, ivshmem shared memory on a macOS host) and calls SendInput to
 * inject mouse/keyboard events into the active desktop.
 *
 * Logs to C:\Windows\AppSandbox\input.log (beside agent.log).
 */

#include "../transport/asb_transport.h"
#include "../../src/core/protocol.h"
#include "guest_gamepad.h"
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#pragma comment(lib, "user32.lib")

#define INPUT_RECV_PACKETS 32

typedef struct {
    BYTE scan[2][256];
    BYTE vk[2][256];
} PhysicalKeyState;

/* ---- Logging ---- */

static void input_log(const char *fmt, ...)
{
    FILE *f;
    va_list ap;
    SYSTEMTIME st;

    if (fopen_s(&f, "C:\\Windows\\AppSandbox\\input.log", "a") != 0 || !f)
        return;
    GetLocalTime(&st);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] ",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* Per-monitor DPI awareness keeps GetSystemMetrics in the same physical pixel
 * space as the host framebuffer coordinates normalized for SendInput. */
static BOOL initialize_dpi_awareness(void)
{
    if (SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return TRUE;
    /* A manifest or compatibility setting may already have set the process
     * default. Input is received/injected on this thread, so override it here. */
    if (SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return TRUE;
    input_log("Cannot enable per-monitor DPI awareness: %lu", GetLastError());
    return FALSE;
}

/* ---- Desktop switching ---- */

static void switch_to_input_desktop(void)
{
    /* The connection loop runs on one thread. Keep its active desktop handle
       until a switch, since CloseDesktop cannot close a handle in use. */
    static HDESK current;
    static HDESK opened;
    BOOL receives_input = FALSE;
    if (!current) current = GetThreadDesktop(GetCurrentThreadId());
    if (current && GetUserObjectInformationW(current, UOI_IO, &receives_input,
                                              sizeof(receives_input), NULL) && receives_input)
        return;

    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desk) return;
    if (!SetThreadDesktop(desk)) {
        CloseDesktop(desk);
        return;
    }
    if (opened) CloseDesktop(opened);
    current = opened = desk;
}

/* ---- Input injection ---- */

static void inject_input(const InputPacket *pkt, UINT mouse_version)
{
    INPUT inp;
    UINT result;
    ZeroMemory(&inp, sizeof(inp));
    switch_to_input_desktop();

    switch (pkt->type) {
    case INPUT_MOUSE_MOVE: {
        inp.type = INPUT_MOUSE;
        if (pkt->param3 == INPUT_MOUSE_NORMALIZED &&
            mouse_version >= INPUT_MOUSE_NORMALIZED_VERSION) {
            if (pkt->param1 > INPUT_MOUSE_ABSOLUTE_MAX ||
                pkt->param2 > INPUT_MOUSE_ABSOLUTE_MAX) return;
            inp.mi.dx = (LONG)pkt->param1;
            inp.mi.dy = (LONG)pkt->param2;
        } else if (pkt->param3 == 0) {
            int screen_w = GetSystemMetrics(SM_CXSCREEN);
            int screen_h = GetSystemMetrics(SM_CYSCREEN);
            if (screen_w <= 1) screen_w = 1920;
            if (screen_h <= 1) screen_h = 1080;
            inp.mi.dx = (LONG)((UINT64)pkt->param1 * INPUT_MOUSE_ABSOLUTE_MAX / (UINT32)(screen_w - 1));
            inp.mi.dy = (LONG)((UINT64)pkt->param2 * INPUT_MOUSE_ABSOLUTE_MAX / (UINT32)(screen_h - 1));
        } else {
            return;
        }
        inp.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(MOUSE_MOVE) failed: %lu", GetLastError());
        break;
    }
    case INPUT_MOUSE_BUTTON: {
        inp.type = INPUT_MOUSE;
        switch (pkt->param1) {
        case INPUT_BTN_LEFT:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            break;
        case INPUT_BTN_RIGHT:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            break;
        case INPUT_BTN_MIDDLE:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            break;
        default:
            return;
        }
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(MOUSE_BUTTON btn=%u down=%u) failed: %lu",
                       pkt->param1, pkt->param2, GetLastError());
        break;
    }
    case INPUT_MOUSE_WHEEL: {
        inp.type = INPUT_MOUSE;
        inp.mi.dwFlags = MOUSEEVENTF_WHEEL;
        inp.mi.mouseData = (DWORD)(INT32)pkt->param1;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(MOUSE_WHEEL delta=%d) failed: %lu",
                       (INT32)pkt->param1, GetLastError());
        break;
    }
    case INPUT_KEY: {
        inp.type = INPUT_KEYBOARD;
        inp.ki.wVk = (WORD)pkt->param1;
        inp.ki.wScan = (WORD)pkt->param2;
        inp.ki.dwFlags = 0;
        if (pkt->param3 & 1) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        if (pkt->param3 & 2) inp.ki.dwFlags |= KEYEVENTF_KEYUP;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(KEY vk=0x%X scan=0x%X flags=0x%X) failed: %lu",
                       pkt->param1, pkt->param2, pkt->param3, GetLastError());
        break;
    }
    }
}

static BOOL is_function_key(UINT32 vk)
{
    return vk == VK_CANCEL || vk == VK_PAUSE || vk == VK_SNAPSHOT ||
           vk == VK_SLEEP || (vk >= VK_BROWSER_BACK && vk <= VK_LAUNCH_APP2);
}

static UINT unicode_utf16(UINT32 scalar, WORD units[2])
{
    if (!scalar || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return 0;
    if (scalar <= 0xffff) { units[0] = (WORD)scalar; return 1; }
    scalar -= 0x10000;
    units[0] = (WORD)(0xd800 + (scalar >> 10));
    units[1] = (WORD)(0xdc00 + (scalar & 0x3ff));
    return 2;
}

static void inject_unicode(const InputPacket *pkt)
{
    WORD units[2];
    UINT count = unicode_utf16(pkt->param1, units);
    INPUT events[4] = {0};
    if (!count || pkt->param2 || pkt->param3)
        return;
    for (UINT i = 0; i < count; ++i) {
        events[i * 2].type = INPUT_KEYBOARD;
        events[i * 2].ki.wScan = units[i];
        events[i * 2].ki.dwFlags = KEYEVENTF_UNICODE;
        events[i * 2 + 1] = events[i * 2];
        events[i * 2 + 1].ki.dwFlags |= KEYEVENTF_KEYUP;
    }
    switch_to_input_desktop();
    if (SendInput(count * 2, events, sizeof(INPUT)) != count * 2)
        input_log("SendInput(UNICODE) failed: %lu", GetLastError());
}

static void inject_relative_mouse(const InputPacket *pkt)
{
    INPUT move = {0};
    move.type = INPUT_MOUSE;
    move.mi.dx = (LONG)(INT32)pkt->param1;
    move.mi.dy = (LONG)(INT32)pkt->param2;
    move.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE;
    switch_to_input_desktop();
    SendInput(1, &move, sizeof(move));
}

static void inject_physical_key(const InputPacket *pkt, PhysicalKeyState *keys)
{
    INPUT inp;
    BYTE *held;
    UINT extended = (pkt->param3 & INPUT_KEY_EXTENDED) != 0;

    if (pkt->param2 > 0xFF ||
        (pkt->param3 & ~(INPUT_KEY_EXTENDED | INPUT_KEY_UP)))
        return;

    ZeroMemory(&inp, sizeof(inp));
    inp.type = INPUT_KEYBOARD;
    if (pkt->param2) {
        inp.ki.wScan = (WORD)pkt->param2;
        inp.ki.dwFlags = KEYEVENTF_SCANCODE;
        held = &keys->scan[extended][pkt->param2];
    } else {
        if (!is_function_key(pkt->param1))
            return;
        inp.ki.wVk = (WORD)pkt->param1;
        held = &keys->vk[extended][pkt->param1];
    }
    if (extended) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (pkt->param3 & INPUT_KEY_UP) inp.ki.dwFlags |= KEYEVENTF_KEYUP;

    switch_to_input_desktop();
    if (SendInput(1, &inp, sizeof(inp)) == 1)
        *held = (pkt->param3 & INPUT_KEY_UP) == 0;
    else
        input_log("SendInput(PHYSICAL_KEY scan=0x%X flags=0x%X) failed: %lu",
                  pkt->param2, pkt->param3, GetLastError());
}

static void release_physical_keys(PhysicalKeyState *keys)
{
    UINT kind, extended, code;

    switch_to_input_desktop();
    for (kind = 0; kind < 2; kind++) {
        for (extended = 0; extended < 2; extended++) {
            for (code = 1; code < 256; code++) {
                BYTE *held = kind ? &keys->vk[extended][code] :
                                    &keys->scan[extended][code];
                INPUT inp;
                if (!*held) continue;
                ZeroMemory(&inp, sizeof(inp));
                inp.type = INPUT_KEYBOARD;
                inp.ki.dwFlags = KEYEVENTF_KEYUP;
                if (kind)
                    inp.ki.wVk = (WORD)code;
                else {
                    inp.ki.wScan = (WORD)code;
                    inp.ki.dwFlags |= KEYEVENTF_SCANCODE;
                }
                if (extended) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
                if (SendInput(1, &inp, sizeof(inp)) == 0)
                    input_log("SendInput(key release) failed: %lu", GetLastError());
                *held = 0;
            }
        }
    }
}

static int send_full(AsbConn *c, const void *buf, int len)
{
    int sent = 0;
    while (sent < len) {
        int n = asb_send(c, (const char *)buf + sent, len - sent);
        if (n <= 0)
            return n;
        sent += n;
    }
    return sent;
}

static BOOL disable_gamepads(AsbConn *c, AsbGuestGamepads *gamepads, UINT *version)
{
    input_log("ViGEmBus gamepad operation failed (%lu). Controller forwarding disabled for this connection.",
              GetLastError());
    asb_guest_gamepads_close(gamepads);
    *version = 0;
    InputPacket reply = { INPUT_MAGIC, INPUT_GAMEPAD_REPLY, 0, 0, 0 };
    return send_full(c, &reply, (int)sizeof(reply)) == (int)sizeof(reply);
}

/* ---- Handle one host connection ---- */

static void handle_conn(AsbConn *c)
{
    InputPacket packets[INPUT_RECV_PACKETS];
    PhysicalKeyState keys = {0};
    UINT keyboard_version = 1;
    UINT mouse_version = 0;
    UINT gamepad_version = 0;
    AsbGuestGamepads gamepads = {0};
    BOOL logged_rumble = FALSE;
    UINT total_packets = 0;
    UINT32 ready = INPUT_READY_MAGIC;
    UINT next_packet = 0, packet_count = 0;
    const int packet_size = sizeof(InputPacket);
    int partial_bytes = 0;

    /* Tell the host we're ready to receive input. */
    if (asb_send(c, &ready, sizeof(ready)) != (int)sizeof(ready)) {
        input_log("Failed to send ready signal.");
        return;
    }
    input_log("Sent ready signal to host. Entering recv loop.");

    for (;;) {
        if (next_packet == packet_count) {
            if (gamepads.pending && !asb_guest_gamepads_retry(&gamepads) &&
                !disable_gamepads(c, &gamepads, &gamepad_version))
                break;
            BOOL waiting_for_rumble = FALSE;
            if (gamepad_version >= INPUT_GAMEPAD_RUMBLE_VERSION) {
                InputPacket rumble[INPUT_GAMEPAD_SLOTS];
                DWORD errors[INPUT_GAMEPAD_SLOTS];
                unsigned count = asb_guest_gamepads_rumble(&gamepads, rumble, &waiting_for_rumble, errors);
                for (unsigned slot = 0; slot < INPUT_GAMEPAD_SLOTS; ++slot) {
                    if (errors[slot]) input_log("ViGEmBus rumble notification failed for slot %u (%lu).", slot, errors[slot]);
                }
                int bytes = (int)(count * sizeof(rumble[0]));
                if (bytes && send_full(c, rumble, bytes) != bytes) break;
                for (unsigned i = 0; !logged_rumble && i < count; ++i) {
                    if (!rumble[i].param2) continue;
                    input_log("Forwarded first ViGEmBus rumble request for slot %u.", rumble[i].param1);
                    logged_rumble = TRUE;
                }
            }
            /* Wake for deferred reports and rumble even without host input. */
            if (gamepads.pending || waiting_for_rumble) {
                int available = asb_poll(c, ASB_GAMEPAD_RETRY_MS);
                if (available < 0) {
                    input_log("Input connection closed while polling gamepads after %u packets.", total_packets);
                    break;
                }
                if (available == 0) continue;
            }
            if (partial_bytes && packet_count)
                memmove(packets, packets + packet_count, partial_bytes);
            int n = asb_recv(c, (char *)packets + partial_bytes, (int)sizeof(packets) - partial_bytes);
            if (n <= 0) {
                input_log("%s after %u packets.",
                           n == 0 ? "Host disconnected" : "recv error", total_packets);
                break;
            }
            int available = partial_bytes + n;
            packet_count = (UINT)(available / packet_size);
            partial_bytes = available % packet_size;
            next_packet = 0;
            if (!packet_count) continue;
        }
        const InputPacket pkt = packets[next_packet++];
        if (pkt.magic != INPUT_MAGIC) {
            input_log("Bad magic 0x%08X, skipping.", pkt.magic);
            continue;
        }
        total_packets++;
        if (total_packets == 1)
            input_log("First packet: type=%u p1=%u p2=%u p3=%u",
                       pkt.type, pkt.param1, pkt.param2, pkt.param3);
        if (pkt.type == INPUT_MOUSE_QUERY) {
            InputPacket reply = {INPUT_MAGIC, INPUT_MOUSE_REPLY, 0, pkt.param2, 0};
            if (pkt.param3 != 0) continue;
            if (pkt.param1 >= INPUT_MOUSE_NORMALIZED_VERSION)
                reply.param1 = INPUT_MOUSE_NORMALIZED_VERSION;
            else if (pkt.param1 >= INPUT_MOUSE_VERSION)
                reply.param1 = INPUT_MOUSE_VERSION;
            if (send_full(c, &reply, (int)sizeof(reply)) != (int)sizeof(reply))
                break;
            mouse_version = reply.param1;
        } else if (pkt.type == INPUT_MOUSE_RELATIVE) {
            if (mouse_version >= INPUT_MOUSE_VERSION && pkt.param3 == 0)
                inject_relative_mouse(&pkt);
        } else if (pkt.type == INPUT_MOUSE_POSITION_QUERY) {
            POINT point;
            InputPacket reply = {INPUT_MAGIC, INPUT_MOUSE_POSITION_REPLY,
                                 (UINT32)INT32_MIN, (UINT32)INT32_MIN, pkt.param1};
            if (mouse_version < INPUT_MOUSE_VERSION || pkt.param2 || pkt.param3) continue;
            switch_to_input_desktop();
            if (GetPhysicalCursorPos(&point)) {
                reply.param1 = (UINT32)point.x;
                reply.param2 = (UINT32)point.y;
            }
            if (send_full(c, &reply, (int)sizeof(reply)) != (int)sizeof(reply))
                break;
        } else if (pkt.type == INPUT_KEYBOARD_QUERY) {
            InputPacket reply = {INPUT_MAGIC, INPUT_KEYBOARD_REPLY, 1, pkt.param2, 0};
            if (pkt.param3 != 0) continue;
            if (pkt.param1 >= INPUT_KEYBOARD_VERSION)
                reply.param1 = INPUT_KEYBOARD_VERSION;
            if (reply.param1 != keyboard_version)
                release_physical_keys(&keys);
            if (send_full(c, &reply, (int)sizeof(reply)) != (int)sizeof(reply)) {
                input_log("Failed to send keyboard reply.");
                break;
            }
            keyboard_version = reply.param1;
        } else if (pkt.type == INPUT_KEY_PHYSICAL) {
            if (keyboard_version >= INPUT_KEYBOARD_VERSION)
                inject_physical_key(&pkt, &keys);
        } else if (pkt.type == INPUT_UNICODE) {
            inject_unicode(&pkt);
        } else if (pkt.type == INPUT_GAMEPAD_QUERY) {
            if (pkt.param2 || pkt.param3) continue;
            if (pkt.param1 >= INPUT_GAMEPAD_VERSION && asb_guest_gamepads_open(&gamepads)) {
                gamepad_version = min(pkt.param1, INPUT_GAMEPAD_RUMBLE_VERSION);
            } else {
                asb_guest_gamepads_close(&gamepads);
                gamepad_version = 0;
            }
            InputPacket reply = { INPUT_MAGIC, INPUT_GAMEPAD_REPLY, gamepad_version, 0, 0 };
            if (send_full(c, &reply, (int)sizeof(reply)) != (int)sizeof(reply)) break;
            input_log("Controller protocol negotiated at version %u.", gamepad_version);
        } else if (pkt.type >= INPUT_GAMEPAD_STATE && pkt.type <= INPUT_GAMEPAD_RESET) {
            if (gamepad_version && !asb_guest_gamepads_receive(&gamepads, &pkt) &&
                !disable_gamepads(c, &gamepads, &gamepad_version)) break;
        } else {
            inject_input(&pkt, mouse_version);
        }
    }
    release_physical_keys(&keys);
    asb_guest_gamepads_close(&gamepads);
}

/* ---- Main: listen on the input channel, accept connections ---- */

int main(void)
{
    AsbListener *l;

    if (!initialize_dpi_awareness()) return 1;

    input_log("Starting (PID=%lu, session=%lu).",
              GetCurrentProcessId(),
              WTSGetActiveConsoleSessionId());

    if (asb_transport_init() != 0) {
        input_log("asb_transport_init failed.");
        return 1;
    }

    l = asb_listen(ASB_CH_INPUT);
    if (!l) {
        input_log("asb_listen(ASB_CH_INPUT) failed.");
        return 1;
    }
    input_log("Listening on input channel (transport=%s).",
              asb_transport_is_ivshmem() ? "ivshmem" : "hyperv");

    /* Accept loop — one host connection at a time. */
    for (;;) {
        AsbConn *c = asb_accept(l, -1);
        if (!c) {
            Sleep(100);
            continue;
        }
        input_log("Host connected.");
        handle_conn(c);
        asb_close(c);
    }
}
