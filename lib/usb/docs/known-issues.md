# Known issues

Where the code of `lib/usb` differs from the documents in this directory. The documents describe the intended behaviour; an entry here is a defect to fix, and goes away with the fix. Each entry names the document section it contradicts and the code that does it.

## protocol.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §3 | a verdict and a collision in one burst: the verdict is taken first, the collision is then a GoodCRC's | the pump emits the collision (INTERRUPT) before transmit success (INTERRUPTA), so the acknowledged frame is parked, re-sent as a duplicate and the policy engine's timer re-armed for it | `ucsi_ppm_phy_pump` in `src/ucsi_ppm_phy.c`, `ucsi_ppm_prl_handle_phy_event` in `src/ucsi_ppm_prl.c` |
| §4 | the staged GoodCRC is staged again after a role change | it is matched on MessageID alone; a role change with no transmit in between leaves the staged frame with the old role bits | `prl_stage_goodcrc` in `src/ucsi_ppm_prl.c` |
| §6 | the collision count belongs to the frame | it is cleared only by a real verdict with no retry parked; a retry presumed sent by the drain or the 15 ms wait leaves its count to the next frame | `prl_drain_rx_fifo`, `prl_frame_in_flight`, `ucsi_ppm_prl_handle_phy_event` in `src/ucsi_ppm_prl.c` |
| §7 | verdicts from before a Hard Reset are not delivered | a transmit failure in the same burst as the Hard Reset reaches the policy engine after its restart; in SrcSendCapabilities it re-arms the advertisement timer | `ucsi_ppm_phy_pump` in `src/ucsi_ppm_phy.c`, `ucsi_ppm_pe_handle_phy_event` in `src/ucsi_ppm_pe.c` |
| §7 | our Soft_Reset waits out a software GoodCRC on the wire | `ucsi_ppm_prl_reset`, which the policy engine calls before queueing the Soft_Reset, clears the GoodCRC-on-wire guard, so the Soft_Reset may be written over it | `ucsi_ppm_prl_reset` in `src/ucsi_ppm_prl.c`, `pe_request_soft_reset` in `src/ucsi_ppm_pe.c` |

## integration.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §6 `has_alt_power` | any read failure counts as no battery | a failed battery-status read is taken as "not fully discharged", and the answer can still be yes | `pd_alt_power_refresh` in `applications/services/pd/pd.c` |
| §6 `sink_current_limit_set` | the latest value is applied, never dropped | the message is put into an 8-slot queue without waiting; a full queue drops it with a log line, and the core, being change-gated, never repeats it. Same for the input voltage threshold | `pd_sink_current_limit_set`, `pd_apply_contract_vindpm` in `applications/services/pd/pd.c` |
| §2 | the two notifications are safe from any context | `pending_flags` is a plain read-modify-write in the notifications and in the tick, so a flag set between the tick's load and store is lost. Latent: nothing calls them from an interrupt today | `ucsi_ppm_notify_fusb302_irq`, `ucsi_ppm_notify_power_supply_ready`, `ucsi_ppm_tick` in `src/ucsi_ppm.c` |
| §5 | the doorbell copy is taken under the image lock | under the firmware's critical section: right on the device, where that masks the intercom's writer, wrong for a transport whose writer runs above it | `usb_pd_worker_ucsi_control` in `lib/usb_v2/src/usb_pd.c` |

