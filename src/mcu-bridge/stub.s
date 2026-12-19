@ SPDX-License-Identifier: GPL-3.0-or-later
@ stub.s: the 0x7266 handler's entry. ext_build.py replaces its prologue (push {r4,lr}; mov r4,r0) with
@ b.w ext_cmd_entry. Ours runs first; anything that is not ours goes on into the stock handler.
        .syntax unified
        .thumb
        .text
        .align  2
        .global ext_cmd_entry
        .thumb_func
ext_cmd_entry:
        push    {r4, lr}
        mov     r4, r0
        bl      bridge_cmd
        cbz     r0, 1f
        pop     {r4, pc}                @ handled
1:      mov     r0, r4
        ldr     r1, =0x004208D9         @ STOCK_CMD7266_BODY: the stock handler after its prologue
        bx      r1
        .ltorg

@ ext_put_entry replaces "bl 0x447ec0" (BAP queue put) at 0x41e9ce, in the CAN receive path. The stock code
@ passes length 8 for every frame; the frame's real DLC is still in r7. Note it for the slot this frame
@ goes into, then go on to the stock put with r0-r3 and lr untouched.
        .global ext_put_entry
        .thumb_func
ext_put_entry:
        push    {r4, r5}
        ldr     r4, =0x204060A9         @ STOCK_BAPQ_PUT_IDX
        ldrb    r4, [r4]
        cmp     r4, #9
        bhs     2f
        ldr     r5, =0x20403F00         @ EXT_DLC_ADDR
        strb    r7, [r5, r4]
2:      pop     {r4, r5}
        ldr     ip, =0x00447EC1         @ STOCK_BAPQ_PUT
        bx      ip
        .ltorg

@ ext_precopy replaces precopy[handle] (table 0x44F540) for the 8 car frames M2 forwards. It runs in the CAN receive
@ path: bridge_capture copies the frame (a few stores, no calls) and returns that handle's own stock precopy, which
@ then runs with the same record; its return value (non-zero: copy into the buffer) goes back to the receive code.
        .global ext_precopy
        .thumb_func
ext_precopy:
        push    {r0, lr}
        bl      bridge_capture          @ r0 <- the stock precopy for this handle (Thumb bit set)
        mov     ip, r0
        pop     {r0, lr}
        bx      ip
