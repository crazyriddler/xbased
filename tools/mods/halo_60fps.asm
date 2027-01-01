; Halo (4D530004.9) 60 fps: objects and first-person arms drawn between ticks,
; with what cutscenes need.
; Lives in the header page, over the logo bitmap (only the dashboard shows it)
; and past the headers (sizeof_headers 0xCC8 -> 0x1000).
;
; Halo ticks 30 times a second; with the limiter at one vblank a frame, every
; other frame runs no tick. t is how far between the last two ticks a frame
; is shown: half a tick back, so 1/2 on one frame and 1 (the last tick) on the
; next at 60 fps.
; - Objects: before each tick their positions and node matrices are copied to
;   PREV. After the frame's ticks (game_time_update), when t < 1, the current
;   values go to CUR and the objects get PREV + (cur - PREV) * t for the
;   director, the observer (camera) and the render; after the frame (before
;   the vblank wait) CUR goes back.
; - First person: the render rebuilds each local player's arms every frame
;   (0xD77E0: the pose from the tick's animations, then the node matrices from
;   the pose and the render camera, 0xA3600). At that call the pose of the
;   last tick (LAST) blends into the current one: quaternions (sign-matched,
;   normalized), translations and scales; the pose comes back after the call.
;
; A node that turned far in a tick (the wheels of a Warthog turn a quarter and
; more) would shrink: halfway between two directions is short of both. Its
; rotation is blended as a quaternion instead ("rigid").
;
; For the cutscenes:
; - An object's centre (+0x50) blends with it. camera_set_relative places the
;   camera from that point (0x120B00): left at the tick's, the camera moved 30
;   times a second beside an object drawn at 60, and the object shook in the
;   picture (the lifepod leaving the Autumn, a10; its landing, a30).
; - Fast objects blend. One that moved more than 4 units in a tick was taken
;   for teleported; now also not when it moved about as far the tick before.
; - A cut (camera_set with no time) shows the tick as it is: an object placed
;   anew for the next shot was drawn once halfway from its place in the last.
; - The scripted camera shake (0x10D070) takes new random numbers and counts
;   its time each frame; the chapter titles (0x11A3A0) count theirs. A frame
;   without a tick still finds the last count of ticks (game time +0x10, only
;   written with a tick): both ran twice as fast. Such a frame now has the
;   shake of the tick and counts nothing.
; - The HUD's hit direction markers (0x10C780) and the scripts' objective text
;   (0xDFB29) count that way too: they read "ran" here instead. The reticle's
;   warnings (0xDD7F9, 0xDD9D5) are left flashing twice as fast on purpose:
;   they catch the eye better.
; - The mouths (halo_mouth.asm): the sound code moves each a step a frame.
BITS 32
ORG 0x10A14

OBJ_ARRAY   equ 0x2FC6AC        ; object header data array (data_t *)
FP_ARRAY    equ 0x276B48        ; first-person weapons: 4 local players of 0x1EA0
GAME_TIME   equ 0x2F8CA0        ; game_time_globals *: +0x0C ticks, +0x18 speed,
                                ; +0x1C leftover (s)
MM_ALLOC    equ 0x1D66D4        ; kernel thunk: MmAllocateContiguousMemory
TICK_FN     equ 0x109760        ; one game tick
TIMEUPD_FN  equ 0xFA920         ; game_time_update(float dt)
WAIT_FN     equ 0xBB060         ; after the frame (vblank bookkeeping)
FP_MATRICES equ 0xA3600         ; node matrices from a pose: stdcall (out, pose, up)
MTX_QUAT    equ 0xB6620         ; ecx a node matrix: stdcall (out quaternion)
QUAT_MTX    equ 0xB5F60         ; edx the matrix of the quaternion at ecx
OBSERVER_FN equ 0x11DD30        ; observer_update(float dt)
SHAKE_FN    equ 0x10D070        ; ax the local player: stdcall (out matrix)
TITLES_FN   equ 0x11A3A0        ; draws the chapter titles
CAM_TIME    equ 0x2331E0        ; the script camera's time left (s)
RNG         equ 0x2E364C        ; the random generator's state

FP_SIZE     equ 0x1EA0          ; +8 weapon, +0x8C the pose: 64 orientations
FP_POSE     equ 0x8C            ; (quaternion, translation, scale: 32 bytes)
POSE_BYTES  equ 64 * 32

; the buffer: the variables, the table, PREV, CUR, the first-person poses
TVAL        equ 0x00            ; t
WRITTEN     equ 0x04            ; CUR holds values (byte)
AMAX        equ 0x08            ; the largest recent tick fraction
BLP         equ 0x0C            ; the pose blended now (0: none)
FPT         equ 0x10            ; each player's tick at its last new pose
FPW         equ 0x20            ; ... its weapon then
FPR         equ 0x30            ; ... poses kept (bytes, up to 2: LAST is valid)
TAB         equ 0x40            ; per object index, 16 bytes: +0 object, +4 salt,
TABSZ       equ 2048 * 16       ; +6 bytes (0: none), +8 offset in PREV / CUR in
AREA        equ 0x3C000         ; dwords, +10 written, +12 how far it moved the
                                ; tick before (squared)
PREV        equ TAB + TABSZ
CUR         equ PREV + AREA
FPA         equ CUR + AREA      ; per player: LAST, the last tick's pose (NEW)
SAVE        equ FPA + 8 * POSE_BYTES ; the pose while blended
BUFSZ       equ SAVE + POSE_BYTES
; object: +0x0C position, +0x50 centre, +0x1A0 node matrices' size (bytes),
; +0x1A2 their offset; PREV / CUR hold them in that order
HEAD        equ 24              ; position and centre

; ---- the call of the tick (0xFAB11)
pre_tick:
    pushad
    call restore                ; (ebp = buf)
    test ebp, ebp
    jnz .have
    push BUFSZ
    call dword [MM_ALLOC]
    test eax, eax
    jz .done                    ; no room yet: the next tick asks again
    mov edi, eax                ; (as the 120 fps mod)
    mov ecx, PREV / 4
    push eax
    xor eax, eax
    rep stosd
    pop eax
    mov [buf], eax
    mov ebp, eax
.have:
    call objects                ; how far each moved in the last tick, while
.moved:                         ; PREV is still the one before
    fldz
    call check
    jnz .none
    fstp st0
    call dist2
.none:
    fstp dword [edi+12]
    call step
    jnz .moved
    call objects
    xor edx, edx
.loop:
    mov word [edi+6], 0
    mov ax, [esi]
    test ax, ax
    jz .next
    mov [edi+4], ax
    mov ebx, [esi+8]
    mov [edi], ebx
    movzx eax, word [ebx+0x1A0]
    add eax, HEAD
    push eax
    add eax, edx
    cmp eax, AREA
    pop eax
    ja .next
    mov [edi+6], ax
    push edx
    shr edx, 2
    mov [edi+8], dx
    pop edx
    pushad
    lea edi, [ebp+PREV+edx]
    mov eax, save
    call walk
    popad
    add edx, eax
.next:
    call step
    jnz .loop
.done:
    popad
    jmp TICK_FN

; ---- the call of game_time_update in the main loop (0xBD8A1)
after_ticks:
    mov eax, [GAME_TIME]
    push dword [eax+0x0C]
    push dword [esp+8]
    call TIMEUPD_FN
    mov eax, [GAME_TIME]
    pop edx
    cmp edx, [eax+0x0C]
    sete [idle]                 ; no tick ran for this frame
    mov edx, [eax+0x10]
    jne .ran
    xor edx, edx
.ran:
    mov [ran], dx               ; the frame's ticks, 0 when there were none
    pushad
    call interp
    popad
    ret 4

; ---- the call after the frame's render (0xBD983)
after_frame:
    pushad
    call restore
    popad
    jmp WAIT_FN

; ---- the call of FP_MATRICES in the first-person rebuild (0xD7CC0)
fp_pose:
    pushad
    call fp_blend
    popad
    push dword [esp+12]
    push dword [esp+12]
    push dword [esp+12]
    call FP_MATRICES
    pushad
    mov ebp, [buf]              ; the pose back
    cmp ebp, 1
    jbe .ret
    xor edi, edi
    xchg edi, [ebp+BLP]
    test edi, edi
    jz .ret
    lea esi, [ebp+SAVE]
    mov ecx, POSE_BYTES / 4
    rep movsd
.ret:
    popad
    ret 12

; ---- the observer's call at the end of a script's camera_set (0x120FAA)
cut_mark:
    cmp dword [CAM_TIME], 0
    jne .go
    mov byte [cut], 1
.go:
    jmp OBSERVER_FN

; ---- the call of the camera shake in the render (0xBC30F)
shake:
    movsx ecx, ax
    lea ecx, [seeds+ecx*4]
    mov edx, [RNG]
    cmp byte [idle], 0
    jne .again
    mov [ecx], edx              ; the numbers the tick's shake is made of
    jmp SHAKE_FN
.again:
    push edx
    mov edx, [ecx]
    mov [RNG], edx
    push dword [esp+8]
    push SHAKE_FN
    call no_ticks
    pop dword [RNG]
    ret 4

; ---- the call of the chapter titles in the render (0x5D3CF)
titles:
    cmp byte [idle], 0
    je TITLES_FN
    push TITLES_FN
    call no_ticks
    ret

; [esp+4], called with no ticks counted for the frame (eax and the stack
; after it as they are)
no_ticks:
    pop dword [ret_to]
    pop edx
    mov ecx, [GAME_TIME]
    push word [ecx+0x10]
    pop word [count]
    mov word [ecx+0x10], 0
    call edx
    mov ecx, [GAME_TIME]
    push word [count]
    pop word [ecx+0x10]
    jmp [ret_to]

; the object headers: ecx of them at esi, the table at edi
objects:
    mov eax, [OBJ_ARRAY]
    movzx ecx, word [eax+0x20]
    mov esi, [eax+0x34]
    lea edi, [ebp+TAB]
    ret

; the next of them: ZF set after the last
step:
    add esi, 12
    add edi, 16
    dec ecx
    ret

; how far the object moved from PREV (squared): its centre, which moves with
; an animation of its root too
dist2:
    lea eax, [ebp+PREV+edx]
    fld dword [ebx+0x50]
    fsub dword [eax+12]
    fmul st0, st0
    fld dword [ebx+0x54]
    fsub dword [eax+16]
    fmul st0, st0
    faddp st1, st0
    fld dword [ebx+0x58]
    fsub dword [eax+20]
    fmul st0, st0
    faddp st1, st0
    ret

; eax (save, load or lerp) for each part of object ebx: ecx floats at edx
walk:
    lea edx, [ebx+0x0C]
    push 3
    pop ecx
    call eax
    lea edx, [ebx+0x50]
    mov cl, 3
    call eax
    movsx edx, word [ebx+0x1A2]
    add edx, ebx
    movzx ecx, word [ebx+0x1A0]
    shr ecx, 2
    jz .ret
    jmp eax
.ret:
    ret

; the object to edi
save:
    mov esi, edx
    rep movsd
    ret

; edi to the object
load:
    mov esi, edi
    mov edi, edx
    rep movsd
    mov edi, esi
    ret

interp:
    call restore                ; (ebp = buf)
    cmp ebp, 1
    jbe .ret
    mov eax, [GAME_TIME]
    fld dword [eax+0x1C]
    fmul dword [eax+0x18]
    fmul dword [c_30]
    fld dword [ebp+AMAX]        ; the frames' tick fractions step by half a
    fmul dword [c_decay]        ; tick from an arbitrary phase: show each frame
    fcomi st0, st1              ; the largest fraction (decaying) back, so the
    fcmovb st0, st1             ; steps stay even (t = 1/2, 1 for any phase)
    fst dword [ebp+AMAX]
    fsubp st1, st0
    fld1
    faddp st1, st0
    cmp byte [cut], 0
    je .shot
    mov byte [cut], 0           ; a new shot: the tick as it is
    fstp st0
    fld1
.shot:
    fst dword [ebp+TVAL]
    fld1
    fcompp
    fnstsw ax
    sahf
    jbe .ret                    ; t >= 1: the frame shows the last tick
    call objects
.loop:
    call check
    jnz .next
    call dist2                  ; more than 4 units in a tick, and more than
    fld dword [edi+12]          ; one and a half times the tick before: it was
    fmul dword [c_faster2]      ; put there, no blend
    fld dword [c_jump2]
    fcomi st0, st1
    fcmovb st0, st1
    fstp st1
    fcompp
    fnstsw ax
    sahf
    jb .next
    jp .next
    mov byte [edi+10], 1
    mov byte [ebp+WRITTEN], 1
    pushad
    lea esi, [ebp+PREV+edx]
    lea edi, [ebp+CUR+edx]
    mov eax, lerp
    call walk
    call rigid
    popad
.next:
    call step
    jnz .loop
.ret:
    ret

; ecx floats at edx: CUR (edi) = them, then PREV (esi) + (them - PREV) * t
lerp:
    push eax
.f:
    mov eax, [edx]
    mov [edi], eax
    fld dword [edx]
    fsub dword [esi]
    fmul dword [ebp+TVAL]
    fadd dword [esi]
    fstp dword [edx]
    add esi, 4
    add edi, 4
    add edx, 4
    dec ecx
    jnz .f
    pop eax
    ret

; after lerp, from the end of object ebx's nodes (edx, esi PREV's, edi CUR's):
; those that turned far get their rotation as a quaternion's
rigid:
    movzx ecx, word [ebx+0x1A0]
.node:
    sub ecx, 0x34
    jb .ret
    sub edx, 0x34
    sub esi, 0x34
    sub edi, 0x34
    mov eax, edx
    call short_axes
    jae .node
    mov eax, esi                ; only between two that are whole themselves
    call short_axes
    jb .node
    mov eax, edi
    call short_axes
    jb .node
    pushad
    sub esp, 64 + 0x34          ; PREV's, CUR's (32 bytes each), the matrix
    mov eax, esp
    push eax
    mov ecx, esi
    call MTX_QUAT
    lea eax, [esp+32]
    push eax
    mov ecx, edi
    call MTX_QUAT
    mov edx, esp
    lea esi, [esp+32]
    call blend
    mov ecx, esi
    lea edx, [esp+64]
    call QUAT_MTX
    lea esi, [esp+64+4]         ; its axes; the scale and place stay lerp's
    mov edi, [esp+64+0x34+20]
    add edi, 4
    push 9
    pop ecx
    rep movsd
    add esp, 64 + 0x34
    popad
    jmp .node
.ret:
    ret

; CF set when the first and last axis of the matrix at eax are shorter than 1
; (squared, together under c_whole: from about 10 degrees between two ticks)
short_axes:
    fld dword [eax+4]
    fmul st0, st0
    fld dword [eax+8]
    fmul st0, st0
    faddp st1, st0
    fld dword [eax+12]
    fmul st0, st0
    faddp st1, st0
    fld dword [eax+0x1C]
    fmul st0, st0
    faddp st1, st0
    fld dword [eax+0x20]
    fmul st0, st0
    faddp st1, st0
    fld dword [eax+0x24]
    fmul st0, st0
    faddp st1, st0
    fld dword [c_whole]
    fxch st1
    fcomip st0, st1
    fstp st0
    ret

; CUR back where interp wrote; ebp = buf on return
restore:
    mov ebp, [buf]
    cmp ebp, 1
    jbe .ret
    cmp byte [ebp+WRITTEN], 0
    je .ret
    mov byte [ebp+WRITTEN], 0
    call objects
.loop:
    cmp byte [edi+10], 0
    je .next
    mov byte [edi+10], 0
    call check
    jnz .next
    pushad
    lea edi, [ebp+CUR+edx]
    mov eax, load
    call walk
    popad
.next:
    call step
    jnz .loop
.ret:
    ret

; ZF set when entry edi holds a snapshot of the object in header esi (same
; salt, address and node size): ebx = object, eax = bytes, edx = offset
check:
    movzx eax, word [edi+6]
    test eax, eax
    jz .no
    mov dx, [esi]
    cmp dx, [edi+4]
    jne .ret
    mov ebx, [esi+8]
    cmp ebx, [edi]
    jne .ret
    movzx edx, word [ebx+0x1A0]
    add edx, HEAD
    cmp edx, eax
    jne .ret
    movzx edx, word [edi+8]
    shl edx, 2
    cmp eax, eax
.ret:
    ret
.no:
    inc eax
    ret

; the pose fp_pose builds (at [esp+0x2C]): keep each tick's, blend LAST into it
fp_blend:
    mov ebp, [buf]
    cmp ebp, 1
    jbe .ret
    mov esi, [esp+0x2C]
    mov eax, esi                ; the player: (pose - FP_POSE - array) / FP_SIZE
    sub eax, [FP_ARRAY]
    sub eax, FP_POSE
    xor edx, edx
    mov ecx, FP_SIZE
    div ecx
    cmp eax, 3
    ja .ret
    xchg eax, ebx
    mov edx, ebx
    shl edx, 12                 ; 2 poses a player
    lea edx, [ebp+FPA+edx]      ; LAST, then NEW
    mov eax, [GAME_TIME]
    mov eax, [eax+0x0C]
    cmp eax, [ebp+FPT+ebx*4]
    je .blend
    mov [ebp+FPT+ebx*4], eax    ; a new tick: LAST = NEW, NEW = the pose
    mov eax, [esi-FP_POSE+8]
    xchg eax, [ebp+FPW+ebx*4]
    cmp eax, [ebp+FPW+ebx*4]
    je .same
    mov byte [ebp+FPR+ebx], 0   ; another weapon: no blend until two poses
.same:
    cmp byte [ebp+FPR+ebx], 2
    adc byte [ebp+FPR+ebx], 0
    pushad
    mov edi, edx
    lea esi, [edx+POSE_BYTES]
    mov ecx, POSE_BYTES / 4
    rep movsd
    popad
    pushad
    lea edi, [edx+POSE_BYTES]
    mov ecx, POSE_BYTES / 4
    rep movsd
    popad
.blend:
    cmp byte [ebp+FPR+ebx], 2
    jb .ret
    fld dword [ebp+TVAL]
    fld1
    fcompp
    fnstsw ax
    sahf
    jbe .ret                    ; t >= 1
    pushad                      ; SAVE = the pose
    lea edi, [ebp+SAVE]
    mov ecx, POSE_BYTES / 4
    rep movsd
    popad
    mov [ebp+BLP], esi
    mov cl, 64
.node:
    call blend
    add esi, 32
    add edx, 32
    dec cl
    jnz .node
.ret:
    ret

; the orientation at esi (quaternion, translation, scale): from the one at edx
; to it by t. Changes eax, ebx, edi.
blend:
    fld dword [edx]             ; the quaternions' dot: LAST's sign flips if < 0
    fmul dword [esi]
    fld dword [edx+4]
    fmul dword [esi+4]
    faddp st1, st0
    fld dword [edx+8]
    fmul dword [esi+8]
    faddp st1, st0
    fld dword [edx+12]
    fmul dword [esi+12]
    faddp st1, st0
    fldz
    fcomip st0, st1
    fstp st0
    seta al
    mov edi, edx                ; the length the blend gets: between theirs
    call qlen                   ; (Halo's quaternions aren't all unit)
    mov edi, esi
    call qlen
    fsub st0, st1
    fmul dword [ebp+TVAL]
    faddp st1, st0
    xor ebx, ebx
.comp:
    fld dword [edx+ebx*4]
    cmp bl, 4
    jae .keep
    test al, al
    jz .keep
    fchs
.keep:
    fld dword [esi+ebx*4]
    fsub st0, st1
    fmul dword [ebp+TVAL]
    faddp st1, st0
    fstp dword [esi+ebx*4]
    inc ebx
    cmp bl, 8
    jb .comp
    mov edi, esi                ; the quaternion scaled to that length
    call qlen
    ftst
    fnstsw ax
    sahf
    je .zero
    fdivp st1, st0
    xor ebx, ebx
.mul:
    fld dword [esi+ebx*4]
    fmul st0, st1
    fstp dword [esi+ebx*4]
    inc ebx
    cmp bl, 4
    jb .mul
    fstp st0
    ret
.zero:
    fstp st0
    fstp st0
    ret

; the length of the quaternion at edi, pushed on the FPU stack
qlen:
    fldz
    xor ebx, ebx
.sq:
    fld dword [edi+ebx*4]
    fmul st0, st0
    faddp st1, st0
    inc ebx
    cmp bl, 4
    jb .sq
    fsqrt
    ret

c_30:    dd 30.0
c_decay: dd 0.99
c_jump2: dd 16.0
c_faster2: dd 2.25
c_whole: dd 1.99
buf:     dd 0                   ; the buffer (0: not yet)
seeds:   dd 0, 0, 0, 0          ; the generator before each player's shake
ret_to:  dd 0
count:   dw 0
cut:     db 0                   ; the camera cut in this frame's ticks
idle:    db 0                   ; no tick ran for this frame
ran:     dw 0                   ; the ticks that ran for this frame
