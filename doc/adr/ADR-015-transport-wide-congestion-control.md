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

- Negotiate transport-wide congestion control (`transport-cc` feedback
  and the transport-wide sequence number header extension), with
  `goog-remb` as fallback.
- The sender estimates the available bitrate from per-packet feedback,
  using delay and loss, and paces RTP.
- Each video session runs its own controller. Its estimate takes
  precedence over REMB and receiver reports.
- Transport-wide sequence numbers and send history belong to the
  transport: all sessions of a BUNDLE share them.
- SDES, non-mux and non-BUNDLE peers keep working.

## Consequences

- Feedback covers every stream on a bundled transport, while bitrate is
  applied per video session.
- Peers without `transport-cc` fall back to REMB and receiver reports.

## Historical evidence

- **Facts:** `5bf0ce46b` and `68bec3125` (2026-09, Gerrit 36086 and
  36087) "rtp-mux: step 4a/4b" add the feedback codec, estimator, pacer
  and negotiation. The controller is created per video session
  (`video_rtp_session.cpp`, `check_RTCP_Info_TCC`), which is checked
  before REMB and receiver reports in `adaptQualityAndBitrate`. Bundled
  `SocketPair`s share the `BundleContext` transport-cc state
  (`socket_pair.cpp`).
- **Documented rationale:** the `68bec3125` body: REMB fallback, and
  keeping SDES, non-mux and non-BUNDLE peers working.
- **Reconstructed:** browser and werift interop tests in the same change
  suggest WebRTC compatibility as a goal; not stated in the review.
