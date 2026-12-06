.section .rodata
.balign 4
.global pcie_native_data
.global pcie_native_end
pcie_native_data:
.incbin PCIE_FIRMWARE_BUNDLE
pcie_native_end:
.section .note.GNU-stack,"",@progbits
