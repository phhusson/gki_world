/* Minimal bionic entry point for the Android-linked FINGER demo. */
.global _start
.type _start,%function
_start:
    mov x0, sp
    ldr x1, [x0]
    add x2, x0, #8
    mov x0, x1
    mov x1, x2
    bl main
    bl exit
