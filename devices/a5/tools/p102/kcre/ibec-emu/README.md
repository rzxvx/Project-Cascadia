Unicorn harness around iBEC.dec (p102): the image is mapped at 0xbff00000 (where it runs), FMI/FMC/sequencer MMIO at
0x31200000 is hooked and every write logged.  `emu_erase.py` runs h2fmi_ppn_erase_blocks (0x9ff080f0), `emu_write.py N`
runs fmiss_ppn_write_multi (0x9ff0af08) for N pages.  Needs /tmp/ib/ibec.bin = build/firmware-p102/iBEC.dec and
`uv run --with unicorn`.  The fake fmi/ppn/request structs hold only the fields these paths read; the FMISS dma length
words in the sequencer program come from guessed fmi[0x34..0x3c], so only the command bytes are trustworthy.
Results: docs/research/p102-nand.md ("Write path").
