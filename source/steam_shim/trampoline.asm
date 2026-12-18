option casemap:none

.code

EXTERN steam_shim_dispatch:PROC
PUBLIC steam_shim_dispatch_trampoline

steam_shim_dispatch_trampoline PROC
    sub rsp, 48h
    mov dword ptr [rsp+20h], r10d
    call steam_shim_dispatch
    xorps xmm0, xmm0
    add rsp, 48h
    ret
steam_shim_dispatch_trampoline ENDP

END
