# Known issues

Where the code of `lib/usb` differs from the documents in this directory. The documents describe the intended behaviour; an entry here is a defect to fix, and goes away with the fix. Each entry names the document section it contradicts and the code that does it.

Found in review, not yet checked beyond a reading of the code named.

## A connector change during the OPM's handling of the previous one is not notified

ucsi-commands.md §4. Every command zeroes CCI in `ucsi_ppm_cmd_dispatch` and `handle_ack_cc_ci` (`ucsi_ppm_cmd.c`) clears the Connector Change Indicator; neither stamps it again when the Connector Status Change bitmap still holds bits the OPM has not read. A contract that lands while the Linux driver works through a connect is then seen only at some later change.

## The Error state keeps the contract

policy-engine.md §7. `pe_to_error` in `ucsi_ppm_pe.c` leaves `pe_explicit_contract`, the negotiated voltage and current and the RDO in place until detach. After the partner's Hard Reset, which the engine ignores in Error, the old contract is still reported to the OPM and to the product's input limits.

## A second parked request replaces the first without a word

policy-engine.md §6, ucsi-commands.md §5: only our own capability query may be replaced. `pe_defer_ams` in `ucsi_ppm_pe.c` has one slot and overwrites it, so a SET_UOR inside the tSinkTx wait of a SET_PDOS re-advertisement loses the re-advertisement with no Error change.

## A deferred collision give-up survives a reset

protocol.md §6. `ucsi_ppm_prl_soft_reset` in `ucsi_ppm_prl.c` does not clear `prl_tx_give_up_pending`; a give-up deferred just before a Hard Reset or a detach is delivered to the policy engine as a failed transmission in the next exchange.

## A chip that stopped answering is configured every 10 ms for ever

type-c.md §9. The configuration retry in `ucsi_ppm_tc.c` has no back-off, and each failed transaction logs a line in the runtime: about a hundred a second for as long as the chip is silent.
