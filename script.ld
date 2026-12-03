ENTRY(system_main)

PHDRS
{
    limine_requests PT_LOAD;
    text PT_LOAD;
    rodata PT_LOAD;
    data PT_LOAD;
}

SECTIONS
{


    .limine_requests 0xffffffff80000000 : ALIGN(4096) {
        /* Must be first */
        QUAD(0xf6b8f4b39de7d1ae)
        QUAD(0xfab91a6940fcb9cf)
        QUAD(0x785c6ed015d3e316)
        QUAD(0x181e920a7852b9d9)
        KEEP(*(.limine_requests))
        /* Must be last */
        QUAD(0xadc0e0531bb10d03)
        QUAD(0x9572709f31764c62)
    } :limine_requests

    
    .text : ALIGN(4096) {
        *(.text .text.*)
    } :text


    .rodata : ALIGN(4096) {
        *(.rodata .rodata.*)
    } :rodata

    .note.gnu.build-id : {
        *(.note.gnu.build-id)
    } :rodata

    .init_array : {
        _init_array_start = .;
        *(.init_array .init_array.*)
        _init_array_end = .;
    } :rodata


    .data : ALIGN(4096) {
        *(.data .data.*)
    } :data


    /* Last to avoid file padding */
    .bss : ALIGN(4096) {
        *(.bss .bss.*)
        *(COMMON)
    } :data


}
