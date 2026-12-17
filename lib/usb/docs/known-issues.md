# Known issues

Where the code of `lib/usb` differs from the documents in this directory. The documents describe the intended behaviour; an entry here is a defect to fix, and goes away with the fix. Each entry names the document section it contradicts and the code that does it.

## integration.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §6 `has_alt_power` | any read failure counts as no battery | a failed battery-status read is taken as "not fully discharged", and the answer can still be yes | `pd_alt_power_refresh` in `applications/services/pd/pd.c` |
| §6 `sink_current_limit_set` | the latest value is applied, never dropped | the message is put into an 8-slot queue without waiting; a full queue drops it with a log line, and the core, being change-gated, never repeats it. Same for the input voltage threshold | `pd_sink_current_limit_set`, `pd_apply_contract_vindpm` in `applications/services/pd/pd.c` |
| §2 | the two notifications are safe from any context | `pending_flags` is a plain read-modify-write in the notifications and in the tick, so a flag set between the tick's load and store is lost. Latent: nothing calls them from an interrupt today | `ucsi_ppm_notify_fusb302_irq`, `ucsi_ppm_notify_power_supply_ready`, `ucsi_ppm_tick` in `src/ucsi_ppm.c` |
| §5 | the doorbell copy is taken under the image lock | under the firmware's critical section: right on the device, where that masks the intercom's writer, wrong for a transport whose writer runs above it | `usb_pd_worker_ucsi_control` in `lib/usb_v2/src/usb_pd.c` |

