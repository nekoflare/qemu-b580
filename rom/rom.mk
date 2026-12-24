# `make rom`: rom/b580.rom, the option ROM, with a UEFI driver for x86-64 and a VBT, all of our own. It takes Clang and LLVM's
# lld-link, and no EDK2. ./b580 has it once it's there (or --rom FILE, or --rom none).
ROM_OBJ = obj/rom/arc.obj obj/rom/driver.obj
rom: rom/b580.rom
rom/b580.rom: obj/rom/pack obj/rom/b580.efi
	obj/rom/pack obj/rom/b580.efi $@
obj/rom/pack: rom/pack.c rom/rom.mk
	@mkdir -p $(@D)
	$(CC) -O2 -g $(WARN) -o $@ $<
obj/rom/b580.efi: $(ROM_OBJ)
	lld-link -nologo -subsystem:efi_boot_service_driver -entry:driver_entry -nodefaultlib -timestamp:0 -out:$@ $^
obj/rom/%.obj: rom/%.c rom/rom.mk
	@mkdir -p $(@D)
	clang --target=x86_64-unknown-windows -O2 $(WARN) -ffreestanding -fshort-wchar -mno-red-zone -MMD -c -o $@ $<
.PHONY: rom

# tests/rom.c is the firmware for the same driver, compiled for this computer.
$(O)/rom/%.o: rom/%.c rom/rom.mk
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARN) -fshort-wchar -MMD -c -o $@ $<
$(O)/tests/rom: $(O)/rom/arc.o $(O)/rom/driver.o
-include $(ROM_OBJ:.obj=.d) $(O)/rom/arc.d $(O)/rom/driver.d
