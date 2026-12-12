# HLG ATC SEI Correction

Some IPTV HLG streams correctly signal BT.2020 / HLG in the SPS VUI, but the ATC (Alternative Transfer Characteristics) SEI still carries `transfer_characteristics=0` (unspecified). Players such as Kodi read that SEI and treat the stream as SDR, so the HLG stream does not trigger the HDR display path and looks washed out.

rtp2httpd can rewrite that conflicting ATC value to `18` (HLG / ARIB STD-B67) while forwarding. Only one byte in the SEI payload is changed; packet length, timing and framing stay untouched, and no media is buffered.

## Enabling

The feature is disabled by default. Enable it on the command line or in the configuration file:

```bash
rtp2httpd --hlg-fix ...
```

```ini
hlg-fix = yes
```

This is a server-wide switch. No extra M3U attribute or per-URL parameter is needed. All clients served by the same instance share the same decision logic.

## Decision logic

With `--hlg-fix` enabled, rtp2httpd evaluates each video PID independently:

1. Assemble the HEVC SPS from TS payloads and parse the VUI `colour_description`.
2. Only when the VUI explicitly says `colour_primaries=9` (BT.2020), `transfer_characteristics=18` (HLG) and `matrix_coefficients=9` (BT.2020 non-constant) is the ATC rewrite enabled for that PID.
3. When an ATC SEI with `transfer_characteristics=0` appears on that PID, rewrite the value in place to `18`.
4. If an ATC `18` is seen first and the current chunk has no `0` to correct, mark the PID as already correct and stop scanning it.

SDR (BT.709 VUI), PQ (HDR10), streams with no colour description, SPS parse failures, H.264 and non-TS data are never modified. When the VUI is inconclusive the relay fails safe and leaves the stream untouched.

The SPS is parsed only once per PID. The result lasts for the lifetime of that stream. If the operator changes the SPS mid-stream, the stream must be re-established before the decision is refreshed.

## Logs

Once enabled, the decision is visible in the logs, for example:

```text
hlgfix: [stream] PID 0x0100 VUI HLG confirmed (primaries=9 transfer=18 matrix=9), ATC rewrite armed
hlgfix: [stream] PID 0x0100 first ATC SEI rewritten after 128 KB
hlgfix: [stream] PID 0x0101 VUI not HLG (primaries=-1 transfer=-1 matrix=-1), ATC left untouched
hlgfix: [stream] PID 0x0100 already HLG (value 18), left untouched
```

- `VUI HLG confirmed`: all three VUI values match; rewrite is allowed.
- `VUI not HLG`: the VUI is missing or not BT.2020 / HLG; this PID is left untouched.
- `already HLG`: the stream already carries ATC `18`; no further scanning is needed.

## Scope and limitations

- Only HEVC video PIDs inside MPEG-TS are processed. H.264, audio-only and non-TS inputs are unaffected.
- At most 16 video PIDs are tracked; PIDs beyond that are not evaluated.
- The SPS buffer is capped at 256 bytes per PID; extra memory is about 4.4 KB per stream.
- Rewriting happens on the forwarding path and adds no forwarding latency; measured overhead is about 0.05% of one core.
- This only fixes an ATC SEI / VUI contradiction. It does not convert SDR content to HDR and does not change the actual brightness range produced by the encoder.

## When to use it

Use this option when a player identifies an HLG channel as SDR while the SPS VUI of the same stream already signals BT.2020 / HLG. If the VUI itself is SDR or unannotated, the stream is not HLG; this feature will not and should not modify it.
