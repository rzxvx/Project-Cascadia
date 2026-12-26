# P103 kernel inputs

`scripts/build-inside.sh` applies the repository's shared A5/S5L Linux 6.12
patches, then installs the P103-specific files in `files/`. These are selected
from danrogit's `cascadia-ipad4-a6x` `ipad4-p103` branch, with original source
headers retained. The five `early/` patches are its P102/A6X early framebuffer
console sequence, also used by the P103 RAM boot. No A5 source file is replaced
in the repository; the overlay is applied only to the separate A6X build tree.

The P103 overlay includes NAND controller sources for read-only investigation.
It does not add a writable NAND install command to the iPad 4 CLI.
