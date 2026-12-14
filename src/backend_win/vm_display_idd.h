#ifndef VM_DISPLAY_IDD_H
#define VM_DISPLAY_IDD_H

#include "viewer_ipc.h"

typedef struct VmDisplayIdd VmDisplayIdd;

/* Create IDD display window for VM. Connects to VM's AF_HYPERV channels
   (:0002 frames, :0003 input, :0005 clipboard writer, :0006 clipboard reader)
   and renders received frames via D3D11. */
VmDisplayIdd *vm_display_idd_create(const ViewerInfo *vm, HINSTANCE hInstance);

int vm_display_idd_run(VmDisplayIdd *display);
void vm_display_idd_request_close(VmDisplayIdd *display);
void vm_display_idd_destroy(VmDisplayIdd *display);
BOOL vm_display_idd_is_open(VmDisplayIdd *display);
BOOL vm_display_idd_is_fullscreen(VmDisplayIdd *display);
BOOL vm_display_idd_set_fullscreen(VmDisplayIdd *display, BOOL enabled);

/* Bring an already-open display window to the foreground/focus.
   Safe to call from any thread; the work is marshaled to the window thread. */
void vm_display_idd_focus(VmDisplayIdd *display);

#endif /* VM_DISPLAY_IDD_H */
