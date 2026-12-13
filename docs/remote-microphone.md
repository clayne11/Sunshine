# Remote microphone

This optional feature receives the encrypted microphone extension implemented by
VoidLink and renders 48 kHz audio to a selected Core Audio or WASAPI playback
endpoint. A virtual audio device exposes that audio as a microphone input to
host apps.

## macOS routing

1. Install a virtual audio device. For Loopback, create a two-channel device
   named `iPad Microphone` containing only the enabled Pass-Thru source. For
   BlackHole, a dedicated two-channel device can serve the same purpose.
2. Set Sunshine's `microphone_sink` to that device's exact Core Audio UID.
   A display name is not a UID. Leave the setting empty to disable reception.
   To list device names, UIDs, and channel counts without changing audio state,
   run `swift scripts/macos-audio/list-devices.swift` from the Sunshine
   checkout and copy the `uid` of the intended virtual device.
3. Enable microphone forwarding in a compatible VoidLink client and grant
   the client microphone permission. Reconnect after changing the host setting.
4. Set receiving apps to follow the macOS default input. When forwarding starts,
   Sunshine selects the input on the configured virtual device. On disconnect it
   restores your previous input unless you selected a different one. Apps pinned
   to a specific microphone may still need their own input setting.

Automatic switching requires a current default input and a virtual device that
macOS accepts as a default input. If switching fails, the configured audio route
still receives the microphone. Sunshine leaves the playback output unchanged.

Keep the Mac's normal playback output selected. Do not use the same virtual
device for both streamed host audio and the remote microphone, and do not add
a speaker monitor to the microphone device. Loopback's
[Pass-Thru documentation](https://rogueamoeba.com/support/manuals/loopback/?page=passthru)
describes how an output becomes an input available to other apps.

## Windows routing

The fork's Windows AMD64 installer configures the `vb_cable` sink when
`microphone_sink` has no saved value. It includes the original VB-CABLE driver
package by [VB-Audio](https://www.vb-cable.com/). VB-CABLE is donationware and
participation is welcome. Windows may need a restart after driver installation.
Enable microphone forwarding in VoidLink. Sunshine selects **CABLE Output
(VB-Audio Virtual Cable)** as the Windows user's default input while forwarding
is active and restores the previous input when forwarding ends. An app that uses
a specific microphone can select **CABLE Output** directly.

For a different Windows audio route:

1. Set up a dedicated virtual playback and recording pair. For Voicemeeter,
   route an unused virtual input strip to an unused virtual output bus. Turn
   off its physical output assignments and keep other strips off that bus.
   VB-CABLE can also provide a dedicated playback and recording pair.
2. From the Sunshine install directory, run `tools\audio-info.exe`. Set
   `microphone_sink` to the exact **playback** endpoint ID. Leave the setting empty
   to disable forwarding. Use a different device for Windows default playback
   and for Sunshine's `audio_sink` and `virtual_sink` so the client does not hear
   its own microphone returned in host audio.
3. Enable microphone forwarding and grant microphone permission in VoidLink,
   then reconnect. Select the virtual **recording** device in the Windows app
   that needs the microphone.

## Session behavior

Only one session can own the microphone receiver. An unavailable endpoint does not
redirect received voice to the speakers, and failure to initialize the receiver
does not stop video or host audio. Disconnecting releases the receiver and its
device. Ending a session also releases any temporary input selection.

Audio sink initialization and disposal run in one isolated worker so a
stalled audio driver cannot block RTSP, video, or session teardown. If that
worker remains stuck inside the driver, microphone forwarding stays unavailable
for later sessions until Sunshine restarts; streaming and reconnects remain
available. A reconnect waits at most 500 ms for normal sink disposal before it
continues without microphone forwarding. The worker retains no session key, UDP
socket, or decoder after the streaming session ends. Cancellation clears the
session's queued frames and prevents a delayed device startup from enabling the
microphone.

## Protocol and limitations

The implementation follows the microphone wire format in
[VoidLink's common client library](https://github.com/TrueZhuangJia/voidlink-c)
at commit `5ec6288caacf07f679123fbd4b2f8ea46ba6724a`: UDP on the server base port
plus 12 (48001 with the default base), 20 ms mono Opus frames, and the negotiated
microphone encryption feature bit. The receiver requires a paired launch,
negotiated encryption, and packets from the streaming client's IP address.
It bounds packet reordering, concealment, and the device queue. The microphone
jitter queue keeps at most four 20 ms packets. When a burst exceeds that limit,
it drops the oldest queued audio and advances playout to the retained window,
rather than preserving old gaps while repeatedly discarding fresh speech.
Skipping audio resets decoder concealment state; it does not expand the queue
or play a catch-up burst into the audio device.

This extension uses AES-CBC without an authentication tag. Its encryption must
not be described as authenticated encryption. Ordinary Moonlight clients do not
gain microphone support by changing the host setting alone. Client releases
may differ from the public source and require interoperability testing.

Host-side buffering does not provide acoustic echo cancellation. With the
client's speakers playing, test conversational audio for echo as well as delay;
the client and receiving app's audio processing affect the result.

Sunshine logs aggregate receiver diagnostics every 10 seconds for the first
minute, every 30 seconds afterward, and once at teardown. These counters report
packet channel mode, real/PLC/synthetic frames, queue and scheduling gaps, and
real decoded PCM peak and RMS in signed 16-bit sample units plus zero and clipped
fractions. Client timestamps are wrapping monotonic milliseconds rather than
audio sample timestamps. The logs never include packet payloads, PCM samples,
session keys, or client addresses.

## Validation before release

Unit tests cover malformed and encrypted packets, ordering, replay rejection,
and the bounded audio queue. They do not establish live compatibility with a
particular client, driver, or host app. Check all of the following on the target
setup before calling microphone forwarding ready:

- Speak from the iPad and observe the virtual input and receiving app meters.
- On macOS, start with a different input selected in Sound settings. Verify that
  connecting with forwarding enabled selects the virtual input and disconnecting
  restores the previous input. Repeat with forwarding off, then with a manual
  change during forwarding. Both should preserve your own selection.
- Play host audio simultaneously and check that it does not enter the virtual
  microphone through digital routing.
- Pause and resume microphone forwarding, then disconnect and reconnect several
  times without restarting Sunshine.
- Remove or disable the virtual device and verify video continues without
  microphone audio being sent to another output.
- Check voice latency and echo while using the intended speakers or headphones.
