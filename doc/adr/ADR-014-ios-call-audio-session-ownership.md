# ADR-014: Route iOS Call Audio per Call in the Daemon's Audio Session

**Status:** Accepted
**Origin:** Contemporary
**Decision date:** 2026-11
**Recorded:** 2026-11-30

## Context

On iOS, an app has a single `AVAudioSession`. Its category, mode,
activation, speaker override and preferred input decide where call audio
plays, and any part of the app can change them. Clients and the iOS
audio layer both wrote to it, and each undid the other's settings: for
example, setting the category drops the speaker override.

The device API (`setAudioOutputDevice`) does not fit iOS calls. It saves a
device index in the preferences and recreates the audio layer, and the iOS
layer offered four fixed outputs, of which only the speaker and the
earpiece did anything. A saved choice carried over into the next call.
iOS changes a call's output on the running session and reroutes without
interrupting audio.

CallKit activates the session for calls and reports it to the app. Apple
asks apps to configure the session and to start call audio only once the
system has activated it.

## Decision

- The iOS audio layer is the only writer of `AVAudioSession`. Clients
  read the session but never change it.
- Clients route a call's audio with `setCallAudioRoute()`, to an output
  from `getAudioOutputDeviceList()`, or to the system's choice with an
  empty route. The route applies to the running session, is not saved,
  and is forgotten when an output is connected or disconnected. Clients
  clear it when their calls end. `setAudioOutputDevice` is not used for
  iOS calls.
- The speaker uses the speaker override. Every other output, including
  the earpiece, is selected through its input with `setPreferredInput`,
  as iOS pairs a call's input and output. Outputs without an input, such
  as Bluetooth A2DP or AirPlay, are not offered.
- With `setCallAudioSessionManaged()` and `setCallAudioSessionActive()`,
  the system owns activation. While managed, the layer sets the session
  up for calls, never activates or deactivates it, and starts its streams
  only while the session is active.
- Route changes do not restart the audio layer or its audio unit. The
  I/O unit converts between the hardware and stream sample rates.

## Alternatives considered

- **Implement `setAudioOutputDevice` on iOS.** The device API saves the
  choice in the preferences and recreates the audio layer. On iOS that
  reconfigures the session in the middle of a call, and the saved choice
  carries over into the next call. Avoiding both would change the API's
  meaning on every platform.
- **Let the client own the session.** The client knows a call's lifetime
  from call signals and CallKit, and could set the session up itself. But
  the layer's audio unit only works with the session set up for what it
  plays, including audio outside calls such as tones and file playback.
  The layer would depend on every iOS client getting that right before it
  starts. Keeping the setup in the layer, on the same queue as the unit,
  keeps them in order and leaves clients to state the route and CallKit's
  activation.

## Consequences

- Session settings no longer conflict, and a call's route does not carry
  over into the next call.
- Clients must clear the route and leave managed mode when their calls
  end, and hide `receiver` on devices without an earpiece; the daemon
  cannot tell.
- The route and the managed state are lost if the audio layer is
  recreated.
- Wired headphones without a microphone are hidden by iOS while the
  speaker plays; a client then sees the earpiece in their place.
- Other platforms ignore these calls and keep the device API.

## References

- Apple: [Responding to audio route changes](https://developer.apple.com/documentation/avfaudio/responding-to-audio-route-changes)
- Apple: [Making and receiving VoIP calls](https://developer.apple.com/documentation/callkit/making-and-receiving-voip-calls)
- Apple: [QA1777, Remote I/O render frame and sample-rate changes](https://developer.apple.com/library/ios/qa/qa1777/_index.html)
