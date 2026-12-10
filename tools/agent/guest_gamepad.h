#pragma once

#include <windows.h>
#include "../../src/core/protocol.h"

#define ASB_GAMEPAD_RETRY_MS 16

typedef struct {
    OVERLAPPED io;
    ULONG request[2];
    ULONGLONG deadline; /* Nonzero while the ready request is outstanding. */
} AsbGamepadReady;

typedef struct {
    ULONG size, serial;
    UCHAR large_motor, small_motor, led;
} AsbVigemNotification;

typedef struct {
    OVERLAPPED io;
    AsbVigemNotification request;
    BOOL queued, failed;
} AsbGamepadNotification;

typedef struct {
    HANDLE bus, event;
    ULONG serials[INPUT_GAMEPAD_SLOTS];
    AsbGamepadReady ready[INPUT_GAMEPAD_SLOTS];
    AsbGamepadNotification notifications[INPUT_GAMEPAD_SLOTS];
    AsbGamepadState pending_state[INPUT_GAMEPAD_SLOTS];
    UINT32 pending;
    ULONGLONG retry_at;
} AsbGuestGamepads;

BOOL asb_guest_gamepads_open(AsbGuestGamepads *pads);
void asb_guest_gamepads_close(AsbGuestGamepads *pads);
BOOL asb_guest_gamepads_receive(AsbGuestGamepads *pads, const InputPacket *packet);
BOOL asb_guest_gamepads_retry(AsbGuestGamepads *pads);
unsigned asb_guest_gamepads_rumble(AsbGuestGamepads *pads, InputPacket *packets,
                                  BOOL *waiting, DWORD errors[INPUT_GAMEPAD_SLOTS]);
