# ADR-015: Adapt Video Bitrate with Transport-Wide Congestion Control

**Status:** Accepted
**Origin:** Retrospective
**Decision date:** 2026-09
**Recorded:** 2026-12-16

## Context

Video bitrate adapted to receiver REMB messages and RTCP receiver
reports. With BUNDLE and rtcp-mux, all media of a call shares one
transport.

## Decision

- Negotiate transport-wide congestion control as specified in the
  transport-cc draft, with `goog-remb` as fallback.
- Estimate the available bitrate at the sender with GCC, and pace RTP.
- The transport-cc estimate takes precedence over REMB and receiver
  reports.
- SDES, non-mux and non-BUNDLE peers keep working.

## Consequences

- Peers without `transport-cc` fall back to REMB and receiver reports.

## Historical evidence

- **Facts:** `5bf0ce46b` and `68bec3125` (2026-09, Gerrit 36086 and
  36087) "rtp-mux: step 4a/4b" add the feedback codec, estimator, pacer
  and negotiation. `adaptQualityAndBitrate` checks the transport-cc
  estimate (`check_RTCP_Info_TCC`) before REMB and receiver reports
  (`video_rtp_session.cpp`).
- **Documented rationale:** the `68bec3125` body: REMB fallback, and
  keeping SDES, non-mux and non-BUNDLE peers working.
- **Reconstructed:** browser and werift interop tests in the same change
  suggest WebRTC compatibility as a goal; not stated in the review.

## References

- [Transport-wide congestion control draft](https://datatracker.ietf.org/doc/html/draft-holmer-rmcat-transport-wide-cc-extensions-01)
- [Google Congestion Control (GCC) draft](https://datatracker.ietf.org/doc/html/draft-ietf-rmcat-gcc-02)
