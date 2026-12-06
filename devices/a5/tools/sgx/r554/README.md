# SGX554 render replay (iPad 4), device-side helpers

Flow (laptop): `tools/sgx/split554.py logs/ios/ipad4/gt_r_tri.bin CAP`, run
`tools/iosgpu/rtemu554.py 64 64 1 4 tri.pay` in RT (tri.pay = the 57 payload
words of the captured render command, `logs/ios/ipad4/gt_r_tri.bin` at CPU
0x62f026), `tools/sgx/rgen554.py CAP RT OUT --codebase 0x9a000000`, copy OUT and
`tools/p102/gmem` to /tmp/rr on the iPad.

- `try.sh [VA=hexword ...]`  reset the GPU, map and load OUT/m_*.bin, patch words, rkick
- `vtry.sh "w0 w1 .."`       same with the VDM stream replaced
- `bp.sh UKOFF ...`          self-loop breakpoints in the microkernel (uk file offsets;
                             a hang there = reached before the fault)
- `patch.sh UKOFF=hex64 ..`  overwrite microkernel instructions, then render
