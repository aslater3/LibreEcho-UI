/*
 * The two openWakeWord feature programs (melspectrogram and embedding,
 * exported to ExecuTorch .pte with the XNNPACK delegate) linked into waked as
 * read-only data.  WAKE_MEL_PTE and WAKE_EMBEDDING_PTE are quoted paths
 * supplied by the Makefile from WAKE_PTE_DIR.  The weights are those of the
 * stock openWakeWord v0.5.1 feature models, converted format only, and stay
 * under the license terms of those models (see the wake feature's
 * MODEL-LICENSE.txt).  The export is deterministic, so the programs are
 * pinned by SHA-256 in the build inputs.
 */
#ifndef WAKE_MEL_PTE
#error "WAKE_MEL_PTE is required"
#endif
#ifndef WAKE_EMBEDDING_PTE
#error "WAKE_EMBEDDING_PTE is required"
#endif

        .section .rodata.le_wake_features, "a", %progbits

        .balign 64
        .global le_wake_mel_pte
        .type le_wake_mel_pte, %object
le_wake_mel_pte:
        .incbin WAKE_MEL_PTE
        .global le_wake_mel_pte_end
le_wake_mel_pte_end:

        .balign 64
        .global le_wake_embedding_pte
        .type le_wake_embedding_pte, %object
le_wake_embedding_pte:
        .incbin WAKE_EMBEDDING_PTE
        .global le_wake_embedding_pte_end
le_wake_embedding_pte_end:

        .section .note.GNU-stack, "", %progbits
