;
; VOID SpesArmCallSmc (ARM_SMC_ARGS *Args)
; x0..x7 <- Args->Arg0..Arg7, SMC #0, Args->Arg0..Arg7 <- x0..x7
;
        AREA    |.text|, CODE, READONLY

        EXPORT  SpesArmCallSmc

SpesArmCallSmc PROC
        sub     sp, sp, #16
        str     x0, [sp]
        mov     x9, x0
        ldp     x0, x1, [x9, #0]
        ldp     x2, x3, [x9, #16]
        ldp     x4, x5, [x9, #32]
        ldp     x6, x7, [x9, #48]
        dsb     sy
        smc     #0
        ldr     x9, [sp]
        stp     x0, x1, [x9, #0]
        stp     x2, x3, [x9, #16]
        stp     x4, x5, [x9, #32]
        stp     x6, x7, [x9, #48]
        add     sp, sp, #16
        ret
        ENDP

;
; VOID SpesDcacheFlush (PVOID Va, SIZE_T Size)
; clean + invalidate every data cache line of the range to the point of coherency (line size from CTR_EL0)
;
        EXPORT  SpesDcacheFlush

SpesDcacheFlush PROC
        cbz     x1, done
        mrs     x2, CTR_EL0
        ubfx    x2, x2, #16, #4
        mov     x3, #4
        lsl     x3, x3, x2
        add     x1, x0, x1
        sub     x4, x3, #1
        bic     x0, x0, x4
        dsb     sy
again
        dc      civac, x0
        add     x0, x0, x3
        cmp     x0, x1
        blo     again
        dsb     sy
done
        ret
        ENDP

        END
