# Known issues

Where the code of `lib/usb` differs from the documents in this directory. The documents describe the intended behaviour; an entry here is a defect to fix, and goes away with the fix. Each entry names the document section it contradicts and the code that does it.

- **Two Hard Resets, not three** (policy-engine.md §7 says nHardResetCount is 2 and the code follows it, the spec reads otherwise): PD R3.2 sends a Hard Reset while HardResetCounter ≤ nHardResetCount and gives up when it is greater (§9.2.3.2, §9.2.4.8, Table 7.11), which is three Hard Resets. `pe_request_hard_reset` in `src/ucsi_ppm_pe.c` gives up at `pe_hard_reset_counter >= UCSI_PPM_PE_HARD_RESET_MAX`, after two.
- **A pending flag set without the atomic operation** (integration.md §3, the notifications may come from any context): `ucsi_ppm_prl_flush_tx` in `src/ucsi_ppm_prl.c` sets `UCSI_PPM_PENDING_PHY_IRQ` with a plain `|=`, while `ucsi_ppm_notify_*` and the tick use atomic operations on the same word. A notification from an interrupt between the load and the store is lost. The runtime in `lib/usb_v2` calls the notifications on the worker thread only, so it does not happen there.
