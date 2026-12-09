    .section .rodata
    .balign 16
    .global flypy_sys_dict_start
    .type flypy_sys_dict_start, @object
flypy_sys_dict_start:
    .incbin FLYPY_SYS_DICT_BIN_PATH
    .global flypy_sys_dict_end
flypy_sys_dict_end:

    .balign 16
    .global flypy_font16_start
    .type flypy_font16_start, @object
flypy_font16_start:
    .incbin FLYPY_FONT16_BIN_PATH
    .global flypy_font16_end
flypy_font16_end:

    /* Mandatory non-executable stack marker for CentOS 7 SELinux Enforcing compatibility */
    .section .note.GNU-stack,"",@progbits
