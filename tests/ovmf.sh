# ovmf.sh: for the scripts beside it: CODE is UEFI's firmware for x86-64, and VARS what it keeps its settings in (to be copied). Empty: there's none.
# OVMF, from the environment, is the folder to look in first.
# Distributions have them in many places.
for pair in "$OVMF/ovmf-code-x86_64.fd ovmf-vars-x86_64.fd" "$OVMF/OVMF_CODE.4m.fd OVMF_VARS.4m.fd" "$OVMF/OVMF_CODE.fd OVMF_VARS.fd" \
  "/usr/share/edk2/x64/OVMF_CODE.4m.fd OVMF_VARS.4m.fd" "/usr/share/edk2/ovmf/OVMF_CODE.fd OVMF_VARS.fd" \
  "/usr/share/OVMF/OVMF_CODE_4M.fd OVMF_VARS_4M.fd" "/usr/share/OVMF/OVMF_CODE.fd OVMF_VARS.fd"; do
  CODE=${pair% *} VARS=${pair% *}; VARS=${VARS%/*}/${pair##* }
  [ -r "$CODE" ] && [ -r "$VARS" ] && break
  CODE=
done
# AROUND is what QEMU is started by, a way around a mistake in 10.2 to 11.1 at least (docs/running.md, "With UEFI"): after a write to
# the flash with UEFI's variables QEMU may sleep through whatever it waits for, as a read of the USB stick. Without io_uring it doesn't.
AROUND=()
enosys -s io_uring_setup true 2>/dev/null && AROUND=(enosys -s io_uring_setup)
