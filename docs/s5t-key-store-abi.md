# S5t exact-target AppleKeyStore ABI check

Status: **PASS for the state/DER contract**, read-only, 2026-11-19.

This record resolves the S5t ABI gate. It does not enable the service on
hardware and does not claim that a boot reached it. The runtime publication
gate is still the board probe's `offline-key-events=1 sheng-aks=1` plus the
actual `/chosen/ephemeral-storage` handoff.

## Inputs

The images are the unmodified 21H461 system cryptex from the original
`044-76034-038.dmg` package. They were extracted on macOS with the Xcode
`dsc_extractor.bundle` and then copied read-only to the build host. The images
are not tracked in this repository.

| Image | SHA-256 |
| --- | --- |
| `/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag` | `9ce9a943d385a036b1fc11ba268c0dae7caab805b90f0a6e8476a8a0e9ccfb3a` |
| `/System/Library/PrivateFrameworks/AppleKeyStore.framework/AppleKeyStore` | `2fb0c01d624fee4210b9a74be3ba3afb203f88aa761359142a21606681f083c7` |

Reproduce the contract check with the extracted images:

```sh
python3 scripts/check-gta4l-key-store-abi.py \
    --mobile-keybag <extracted>/MobileKeyBag \
    --apple-keystore <extracted>/AppleKeyStore \
    --output build/s5t-key-store-abi.json
```

The checker verifies both image hashes and reads only the bytes named below.
It does not execute them, open a keystore or supply keys.

## Lock state (selector 7)

`AppleKeyStore` `_aks_get_lock_state` at `0x202fbfc38` builds a one-word
scalar input and a one-word scalar output, then calls `IOConnectCallMethod`
with selector `7`:

```text
202fbfc98  mov w1, #0x7        ; selector
202fbfc9c  mov w3, #0x1        ; scalar input count
202fbfc8c  add x2, sp, #0x20   ; input scalar
202fbfc90  add x6, sp, #0x18   ; output scalar
202fbfc94  add x7, sp, #0x14   ; output count
```

`MobileKeyBag` `_MKBUserUnlockedSinceBoot` at `0x1b5192198` consumes the
result as a bit mask:

```text
1b5192200  ubfx w0, w8, #2, #1   ; unlocked-since-boot = bit 2
1b5192208  and  w8, w8, #0x4     ; remember the same bit
```

The component returns `4` for selector 7, which is exactly that bit. It also
requires exactly one scalar input and one scalar output, matching the call.

## System handle (selector 14)

`_aks_get_system` at `0x202fd5374` uses selector `14` (`0xe`), one scalar
input (the caller's handle) and one scalar output. The component returns
system handle `0`. No keybag is created or opened.

## Device state (selectors 17 and 35)

`_aks_get_device_state` at `0x202fbfc04` sets selector `0x11` (17);
`_aks_get_extended_device_state` at `0x202fc19fc` sets selector `0x23` (35).
Both tail-call `__get_device_state`, which:

```text
202fc1384  mov w22, #0x1000       ; structure output capacity
202fc13d8  bl  IOConnectCallMethod
```

The call has one scalar input, no scalar output and a structure-output buffer
plus size. After success, `__get_device_state` passes the returned bytes to
`_decode_extended_state` at `0x202fc14dc`, which reads a DER dictionary and
writes a `0x30`-byte state record at these offsets:

| Key | Record offset | Width |
| --- | --- | --- |
| `ss` | `0x00` | u32 |
| `sls` | `0x04` | u32 |
| `sb` | `0x08` | u64 |
| `sfa` | `0x10` | u32 |
| `sgs` | `0x14` | u32 |
| `sas` | `0x1a` | u64 |
| `sgpe` | `0x22` | u64 |
| `srcd` | `0x2a` | u32 |
| `sms` | `0x2e` | u8 |
| `bh` | `0x2f` | u8 |

The parser compares each key against the recorded DER UTF8String TLVs in
`__const`:

```text
0c 02 "ss"    0c 03 "sls"   0c 02 "sb"    0c 03 "sfa"
0c 03 "sgs"   0c 03 "sas"   0c 04 "sgpe"  0c 04 "srcd"
0c 03 "sms"   0c 02 "bh"
```

The component's `native_aks_encode_state` emits a DER SET of
SEQUENCE{UTF8String, INTEGER} with these ten keys in this exact order. It
returns zero for every other key and sets `ss=4` and `sls` to the configured
lock state. That is the ABI the parser expects; no extra key is required and
no invented key is supplied.

## Refusal boundary

The component succeeds without outputs for selectors
`0, 4, 5, 9, 12, 13, 26, 27, 55, 101, 102`. The live 21H461 libaks code uses
selector 26/27 for assertion hold/drop and 101 for assertion consume; selector
9 is the unlock-device entry point. The remaining entries are handshake or
bookkeeping calls that do not carry a state reply.

Every other selector returns `0xe00002c7` (unsupported), and a missing
argument block returns `0xe00002bc`. In particular, an operation that would
need a real keybag (key creation, passcode, secret change, key wrapping,
identity, backup or SEP operation) is refused rather than answered with a
fabricated success. This is the safety property the board gate relies on.

## What this does not prove

- It does not execute `MobileKeyBag`, `AppleKeyStore` or the component.
- It does not supply a key, keybag, passcode or secure-storage operation.
- It does not prove that userland opens the published service. The S5t
  panic counters (`aks=` and `cli=`) must show that on the next boot.
- It does not qualify secure persistent keybags. Publication stays on the
  ephemeral handoff (`/chosen/ephemeral-storage == 1`) or, for the 18.7.12
  persistent-Data fixture only, an explicit `gta4l-key-fixture=1` opt-in;
  the same refusal boundary remains in force.
