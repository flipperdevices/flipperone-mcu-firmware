# Pocket Lists

## Counterpart

[`scripts/pocket_lists.py`](../../scripts/pocket_lists.py) transfers one of three lists. A QR reader can also take a plain-text copy of the remaining tasks offline.

## Transport

Close Pocket Lists before transferring over the [MCU console](Console.md). Uploading replaces the selected slot, including the checkmarks. The helper reads the slot back to verify it. Downloading creates a new file.

```shell
python scripts/pocket_lists.py put 2 groceries.md --port PORT
python scripts/pocket_lists.py get 2 checked.md --port PORT
```

Use one heading and 1–12 tasks. Keep private information out of lists. The MCU stores them in plain text, and the console can keep command history.

```markdown
# Saturday market
- [x] Sourdough
- [ ] Fresh basil
- [ ] Oat milk
```

## Source of truth

[`PocketList`](../../applications/main/pocket_lists/pocket_lists_i.h) defines the record. [The store](../../applications/main/pocket_lists/pocket_lists_store.c) owns the console commands and flash access.

## Versioning

Version 1 uses the same 408-byte record in flash and over the console. Reject unknown versions, malformed fields and incorrect lengths.

## Contract

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 1 | Version |
| 1 | 1 | Task count |
| 2 | 2 | Little-endian checkmarks, bit 0 for the first task. Unused bits are zero. |
| 4 | 20 | Title, up to 19 characters |
| 24 | 384 | Twelve 32-byte rows, each up to 31 characters |

Fields contain printable ASCII with at least one non-space character, a terminating zero and zero padding. Unused rows are zero. A missing slot supplies a starter list. Edits save after 1.5 seconds of inactivity, on a slot change or on normal exit. An asterisk beside the count indicates unsaved progress.

- `lists get N` returns `LIST` followed by a space and 816 lowercase hex digits.
- `lists put N HEX` validates a complete record before saving it and returns `OK` on success.
- Slots run from 1 through 3. Replies beginning with `BUSY`, `ERROR` or `Usage` indicate failure.

Each QR page begins with its number and the page count, for example `1/2`. Each remaining task begins on a new line with `- `. Pages preserve order and never split a task. The title and completed items are omitted.

## Changing it

Update the app, helper, contract and both test suites together. A new record layout needs a version bump and a plan for existing flash records.
