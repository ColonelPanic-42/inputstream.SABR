# How inputstream.sabr works

## The problem

YouTube streams over SABR (server ABR) to its own players: instead of fetching segments from fixed addresses
as DASH does, the player POSTs a `VideoPlaybackAbrRequest` (protobuf) to one `serverAbrStreamingUrl` and gets
back a UMP stream (YouTube's framing) carrying whichever segments the server decided to send next. Some
clients get no other kind of address, so Kodi, which only knows DASH, HLS and plain files, can't play them.

inputstream.sabr is a Kodi InputStream add-on that speaks SABR and demuxes the segments itself, handing Kodi
ready packets. The calling add-on keeps everything YouTube-specific above the stream (player requests,
sign-in, format choice); see the README for the properties it passes.

## Layers

```
 Kodi VideoPlayer
      │  Open / GetStream / DemuxRead / DemuxSeekTime            src/kodi/   (the only Kodi-dependent code)
      ▼
 CInputStream ──────────────── KodiTransport (POST via kodi::vfs::CFile)
      │                                 ▲
      ▼                                 │ net::Transport
 player::Downloader (own thread) ── Session ── UMP PartParser ── SABR Messages / Request
      │                                 │                           └── protobuf Reader / Writer
      │                                 ▼ SegmentSink
      └──────────────────────────► demux::Demuxer ── TrackBuffer ─┬─ mp4 InitSegment / Fragment / Boxes
                                                                  └─ webm InitSegment / Cluster / Ebml
```

Everything outside `src/kodi/` is plain C++17 in the `sabr_core` library, tested on its own with googletest.

| Module | Job |
|---|---|
| `protobuf/Writer`, `Reader` | protobuf wire format: write varint, bytes, string and message fields; read fields one at a time |
| `ump/PartParser` | split the reply body into UMP parts as bytes arrive (UMP's varint has its length in the first byte's leading one bits) |
| `sabr/Messages` | decode the parts the add-on acts on: media header, format metadata, request policy, redirect, error, seek, protection status, context update and sending policy |
| `sabr/Request` | encode `VideoPlaybackAbrRequest`: client ABR state, formats initialized and held, ustreamer config, selected formats, streamer context |
| `sabr/FormatState` | per format: metadata, whether the init segment arrived, the run of segments held (reported back as a `BufferedRange`) |
| `sabr/ContextStore` | the SABR contexts the server hands out and which of them to send back |
| `sabr/Session` | one request at a time: build it, send it, read the reply, reassemble segments, keep the cookie, contexts, redirect, backoff and readahead target |
| `sabr/Properties` | turn the caller's ListItem properties into the session's configuration |
| `sabr/NResolver`, `NSolver`, `PlayerCache`, `util/NParam` | solve an address's `n` with the caller's player script: prepare the player once per version, keep it, answer challenges (see Addresses with `n`) |
| `js/Engine`, `util/RunWithStack` | a QuickJS runtime that runs scripts within limits on memory, stack and time; a thread with a large stack for it |
| `player/Downloader` | run the session on its own thread, ahead of playback by the server's readahead target, with retries; adapt the quality and apply audio track choices |
| `player/BandwidthEstimator`, `QualityChooser` | an averaged bandwidth estimate from reply sizes and times; the video format to play next |
| `media/Track` | what a container parser reports, whatever the container: the track (with its colour description), and each sample's times and place |
| `media/CodecProfile` | a codec's profile from its configuration bytes: avcC, av1C, or VP9's CodecPrivate features |
| `mp4/Boxes`, `InitSegment`, `Fragment`, `Colour` | fragmented MP4: box walking, the track's codec and extradata, each sample's times and bytes |
| `webm/Ebml`, `InitSegment`, `Cluster`, `Colour` | WebM: EBML element walking, the track from Tracks, each block's time and bytes from the Clusters |
| `demux/TrackBuffer`, `Demuxer` | packets per stream in microseconds; hand them out in decode order across audio and video |
| `kodi/InputStream`, `StreamInfo`, `KodiTransport`, `ErrorMessage`, `Addon` | Kodi's InputStream API, describing streams to Kodi, HTTP through Kodi, translated error messages, the add-on entry point |

## One request

1. `Session::BuildRequest` reports the player time, the formats whose init segments arrived, one
   `BufferedRange` per format (the run of segments held since playback started or moved), the ustreamer config
   from the player response, the selected audio and video formats, and the streamer context: client name and
   version, PO token if any, the playback cookie and the SABR contexts to send.
2. `KodiTransport` POSTs it to the SABR address with `&rn=<request number>&ump=1&srfvp=1&alr=yes` added.
3. The reply is read in 64 KB chunks into the UMP parser. Each part is handled as it completes:
   - `MEDIA_HEADER` opens a segment under its header id, `MEDIA` parts append its bytes, `MEDIA_END` hands it to
     the sink: an init segment once per format, a media segment only if it isn't already held.
   - `FORMAT_INITIALIZATION_METADATA` gives a format's length and last segment number.
   - `NEXT_REQUEST_POLICY` sets the readahead target, the backoff before the next request and the cookie.
   - `SABR_REDIRECT` moves later requests to another address; `SABR_SEEK` moves playback.
   - `SABR_CONTEXT_UPDATE` and `SABR_CONTEXT_SENDING_POLICY` update the contexts.
   - `RELOAD_PLAYER_RESPONSE` asks for a fresh player response (see Reloads below).
   - `SABR_ERROR` `sabr.no_audio_selected` or `sabr.no_video_selected` refuses the selected format of one
     stream (YouTube's ultra-low formats, 597 to 600): the Downloader drops it from the formats it adapts among
     and switches to the remaining one nearest its bitrate (`FORMAT_REFUSED`). Other `SABR_ERROR`s, and
     `STREAM_PROTECTION_STATUS` 3 (attestation required), stop playback.
4. A failed request or a reply cut short is retried (three times, with growing pauses); the rest is fatal. A
   segment a reply broke off in is kept and named in the next request (`partial_segments`, with how many bytes
   are held); YouTube's server then resumes it from that offset (the media header's
   `offset_from_start_of_segment`), and the two parts are joined. A reply starting it over replaces it.
5. A gzip-compressed segment (media header compression type 1) is inflated once all of it has arrived.
   An uncompressed media segment is also given to the Demuxer after each `MEDIA` part (`OnMediaProgress`):
   its `TrackBuffer` reads the frames whose bytes are here (the complete `moof` and the samples within what
   arrived; or the complete WebM blocks, but the last) and queues those it hadn't, deciding on the first
   whether the segment is kept. So Kodi gets a segment's first frames as they arrive, not once the whole
   segment (often 1 to 5 MB) has: on the Vero this took about 0.3 s off a seek, of about 4 s that are
   mostly Kodi refilling its own buffer.
6. When the download stops, for a seek or the end of playback, `Session::Abort()` ends the reply being read
   between two reads, so a seek doesn't wait for a long reply.

## Live streams

A live stream's (or premiere's) SABR address has `source=yt_live_broadcast` (or `yt_premiere_broadcast`); the
same client player responses that play videos give one, and the TV client gives nothing else for live.

- **Start:** the first request asks for the live edge with a player time later than any segment
  (`LIVE_EDGE_MS`, as YouTube's web player sends); the server answers with `SABR_SEEK` to the head.
- **Segments:** no init segments come. Each media segment carries its own: an MP4 one starts with `ftyp` and
  `moov`; a WebM one is a whole file, the Cluster inside a Segment of unknown size. The `TrackBuffer` takes a
  format's track from its first segment, once, and a format played again after another starts a new
  generation, since no init segment comes to start one.
- **Times** are the stream's media times, about 15 billion ms into a 24/7 stream. `LIVE_METADATA` gives the
  head and the seekable (DVR) window; Kodi gets the window through `GetTimes` (`ITIME`): its start shown as
  0, the newest playable segment as the end, so the timeshift bar works and a seek lands in media time. The
  stream is real-time, so Kodi keeps near the edge.
- **Pacing:** at the edge a reply brings nothing new until the next segment is made, so after such a reply
  (and no backoff) the Downloader waits a second.
- **Quality:** at the edge the server sends a segment as it is encoded (on the Vero, 5 s of media took 5 s),
  so such a reply measures the format's bitrate, not the connection. A live reply counts towards the
  bandwidth estimate only if it delivered its media at least four times faster than real time (replies
  catching up, at the start or after a seek or switch, came 15 to 40 times faster). Live media headers give
  no segment duration, so each format learns it from consecutive segments' starts. Switching up needs no
  10 s held, since at the edge what is held is bounded by how far behind the newest segment playback is;
  instead, after a switch a live stream waits 30 s before switching up again. On the Vero H.264 and VP9
  climbed from 144p to 720p or 1080p within a minute and held there.
- **The end:** a live stream counts as finished, so the download stops and Kodi plays out what it has, once
  both streams are held up to the newest segment and either `LIVE_METADATA` says the broadcast has ended
  (`post_live_dvr`) or that segment has stayed the newest for 30 updates (about 30 s at the edge: it went
  offline). Neither has been seen on the Vero yet: it is covered by unit tests.
- **Server seeks:** the server answers most requests by moving playback to the start of the segment holding
  the player time, and a format switch with a seek to the new format's segment boundary (`SABR_SEEK` from a
  live DVR seek). A seek within what both streams hold only moves the player time, keeping what is held (or
  the server sends it again, and seeks again); one outside it starts over. Kodi plays seconds behind where
  the server places playback, so in a live stream the position Kodi reports never moves the player time
  back; seeks do.

Checked on the Vero with a 24/7 stream (12-hour window) in H.264 and VP9, with AAC: playback starts at the
edge, runs at real time through quality and format switches, and a seek 5 minutes back plays on from there.

## Reloads

A SABR address stops working a few hours after its player response (its `expire` parameter), and the server
can ask for a fresh player response at any time. The add-on can't make player requests, so the caller passes
`reload_url`, and the Downloader reloads through it (`RequestReload`, a GET):

- when a reply carried `RELOAD_PLAYER_RESPONSE` (`reason=requested`, with the server's token for the player
  request),
- a minute before the address expires (`reason=expired`), once per address,
- when a request has failed four times in a row (`reason=expired`).

`Session::ApplyReload` then goes on with the fresh address, ustreamer config and PO token from where playback
is: what is held stays, and the SABR contexts start over, as googlevideo's client does. Two reloads without a
request working in between, a reload that fails, or a reload request with no `reload_url` end playback.

Segment times come from each media header's time range (ticks at a timescale): YouTube leaves the header's
millisecond fields out.

## Addresses with `n`

The web and TV clients' addresses carry `n`, a challenge googlevideo checks: each request is refused (HTTP 403)
until `n` is replaced by the answer the player script that issued the address computes from it. With
`player_url`, `CInputStream` makes an `NResolver`, which solves the address's `n` before the Session starts
and each reloaded address's after the reload.

The answer comes from yt-dlp-ejs, yt-dlp's solver, which finds the `n` computation in the player script by
parsing it (meriyah) and extracting the functions it needs (astring), running here on QuickJS-ng:

- `NSolver` has two calls, each in a fresh `js::Engine` on a thread with a 16 MB stack (the parser recurses
  deeply; default thread stacks are 512 KB on macOS and about 1 MB on Android and Windows):
  `PreparePlayer` parses a player script into the solver's preprocessed form, and `SolveN` answers one
  challenge against that form.
- Preparing is the slow step: on a Vero V about 42 s of which 24 s is parsing the 2.5 MB script, 4 s
  generating code and 14 s the solver's own walk (measured December 2026), 58 s with fetching the player
  and the first answer. Kodi shows a notice meanwhile (`AnnouncePreparing`). The preprocessed form (about
  4 MB) is kept by `PlayerCache` in the add-on's profile folder, one file per player variant
  (`tv-player-ias-tcl.js`, `base.js`) headed by the player version it came from, so a new version replaces it.
- With the prepared form at hand an answer takes about 2 s; `NResolver` remembers each answer for the
  playback.

The engine's limits (384 MB, an 8 MB JavaScript stack, 3 minutes per call) are well above what the solver
needs (under 128 MB and 128 KB of stack on the Vero). When `n` can't be solved, playback stops with its own
message; a reload whose `n` can't be solved counts as a failed reload.

## Threads

- **Kodi's demux thread** calls `DemuxRead`, which waits up to 100 ms on the Demuxer for the next packet and
  otherwise returns an empty packet so Kodi keeps polling. Each packet handed over updates the player time.
- **The download thread** (`Downloader::Run`) requests while the formats are held less than the readahead
  target past the player time, waits the server's backoff, and marks the Demuxer ended when the video is
  complete or playback can't continue.
- The Demuxer is the only object both threads touch; a mutex and a condition variable guard it. Seeking stops
  the download thread first, so the Session itself is only ever used by one thread.

## Demuxing

SABR segments are fragmented MP4 or WebM, a separate stream per format, so the add-on demuxes them itself rather
than handing Kodi a byte stream. Each stream's init segment decides its container (WebM starts with an EBML
header):

- **Fragmented MP4:** the init segment gives the track's codec and extradata (`avcC`, `av1C`, or the
  AudioSpecificConfig from `esds`), and each media segment's `moof` (`tfhd`, `tfdt`, `trun`) gives every sample's
  decode and presentation time, duration, sync flag and bytes in the `mdat`.
- **WebM:** the init segment is the EBML header and a Segment holding Info (the timecode scale) and Tracks (codec,
  CodecPrivate such as OpusHead, picture size or audio layout), cut off before the first Cluster; its Segment
  claims the whole file's size, so the EBML reader treats over-long elements as running to the end. Each media
  segment is whole Clusters: a Timecode, then SimpleBlocks whose relative times, keyframe flags and frames become
  the samples. VP9 and Opus blocks are already in presentation order, so decode time equals presentation time;
  durations come from the gap to the next block, or the track's DefaultDuration.

Packets go to Kodi in decode order across both streams, each only once the other stream has a later packet
queued (or has ended), so audio and video stay interleaved.

## Adaptive quality

YouTube's players choose their formats themselves and tell the server, which then sends the segments that
follow what the player reports holding:

1. After each reply the Downloader adds its size and duration to `BandwidthEstimator` (an exponentially weighted
   average, replies under 64 KB left out) and asks `ChooseVideo` for the format to play: the tallest within 80 %
   of the estimate and no taller than the display Kodi reports through `SetVideoResolution` (its largest mode
   when Adjust refresh rate is on and the GUI is smaller, as Kodi then switches the mode for the video;
   `ChooseDisplaySize`), and of several
   that tall the lowest bitrate (formats of different codecs can mix, and at one height the more efficient
   needs less), keeping a format as tall that still fits. It switches down at once but up only with 10 seconds
   held. `ChooseAudio` picks among the playing track's formats the highest bitrate within the other 20 %, by
   the same rules.
2. Each request reports the estimate, the display size and the height settled on (ClientAbrState 23, 18/19, 21).
3. `Session::SelectVideoFormat` and `SwitchAudioFormat` switch (`StreamFormats` keeps each stream's): until the new format's first media segment arrives, requests select
   it, report what is held of the old format and list it as initialized, and ask from where the old one is
   held to; the server sends the new format from there. (Claiming the old format is held to its end, which
   works for requests naming one format, makes the server send no more video when both share a request.)
4. The new format's init segment starts a new **generation** of the stream in its `TrackBuffer`, which reads
   each format's segments with its own init segment, so the codec and container can change (VP9 in WebM to
   H.264 in MP4) and a late segment of the old format is still read right. When the
   first packet of that generation comes up, the Demuxer returns `STREAM_CHANGE` instead, with `Track()` already
   describing the new format; `DemuxRead` sends Kodi `DEMUX_SPECIALID_STREAMCHANGE`, Kodi asks `GetStream()`
   again and reopens its decoder with the new extradata and size, and the packet follows.
5. Around a switch the server sends segments out of order and overlapping, so each segment is merged into the
   queue by time: a segment starting at or before the last packet handed to Kodi is dropped whole (its tail alone
   would start without a keyframe), older-generation packets a newer segment covers are dropped, an older
   segment is dropped where a newer generation is queued, and repeats are skipped.
6. When the codec changes, Kodi on the Vero can't open the new decoder while the old one is held (Amlogic
   allows one), so its video thread switches once the old format's queued packets have played: a down-switch
   takes effect several seconds later.

## Audio tracks

The caller passes one or more formats per track. The InputStream lists every track once as an audio stream
(ids 2, 3, ...), each described with the playing track's format and its own language, name and default,
original and dubbed flags. When the viewer picks another, Kodi closes the audio stream, opens the new one
(`OpenStream`) and seeks to the current time; the InputStream gives the track to the Downloader, which picks
the track's format with the bitrate nearest the playing one's (tracks' formats of one quality differ by a few
kbit/s) and hands it to the Session (`Session::SelectAudioFormat`), so the next request selects it and names
its track (ClientAbrState 69). The download thread starts over from the player time itself rather than
waiting for that seek: when Kodi restores the track picked last time as playback starts, it doesn't seek.

## Colour and HDR

Each video stream's init segment also says how its sample values map to colours, and Kodi passes that to the
decoder and the display (on Amlogic devices, on to the video driver that signals HDR over HDMI):

- **The code points:** matrix, primaries and transfer, as ISO/IEC 23001-8 numbers (BT.2020 with PQ is 9, 9 and
  16; with HLG, 9, 9 and 18), and the range. WebM keeps them in the track's Colour element; MP4 in the sample entry's `colr` box (nclx).
  Kodi's colour enums use the same numbers, so they pass straight through.
- **The mastering display** (SMPTE ST 2086): WebM's MasteringMetadata (floats) or MP4's `mdcv` (fixed point, its
  primaries in green, blue, red order).
- **Content light levels** (MaxCLL, MaxFALL): WebM's Colour element or MP4's `clli`.
- **The codec profile:** H.264's profile_idc from `avcC`, AV1's seq_profile from `av1C`, VP9's from WebM's
  CodecPrivate features (profile 2 is 10-bit). Kodi's hardware decoders use it to decide what they can play.

YouTube's HDR formats are VP9 profile 2 in WebM (`vp9.2`) and 10-bit AV1 in MP4, both BT.2020 with PQ (HDR10)
and both carrying a mastering display and content light levels.

### Dynamic metadata

What YouTube serves, from the segments of eight HDR uploads (December 2026), several of them titled HDR10+
or Dolby Vision:

- **HDR10+** reaches viewers only in VP9.2 WebM: each frame is a BlockGroup with a BlockAdditional of
  BlockAddID 4 (ITU-T T.35), declared by a BlockAdditionMapping of type 4 in the track. The AV1 formats of
  the same videos carry no metadata OBUs.
- **Dolby Vision** isn't served: no format names a Dolby Vision codec, and no init segment carries its
  configuration.

The add-on reads those BlockGroups' frames and leaves the BlockAdditions, so an HDR10+ video plays as HDR10
with its static metadata. Kodi 21 has no use for the dynamic metadata of VP9: its FFmpeg decoder path takes
only static metadata from frames, its Android MediaCodec path handles HDR10+ only inside HEVC, and the
Amlogic decoder ignores packet side data. An add-on also can't attach side data to a packet safely, since
Kodi frees it with FFmpeg's allocator.

## Limits of this version

- Codecs: H.264, AV1 and VP9 video; AAC, E-AC-3 and Opus audio. WebM blocks with lacing are refused (YouTube
  doesn't lace). HDR10 and HLG are described to Kodi (HLG checked on the Vero in VP9 and AV1). HDR10+
  plays as HDR10, its dynamic metadata left out (see Dynamic metadata); YouTube serves no Dolby Vision.
- Captions come only as subtitle files from the caller. SABR has a field for caption formats
  (`selected_caption_format_ids`), but none of the clients whose SABR addresses play without a PO token
  (visionOS, iOS, Android, TV) lists a caption format in `adaptiveFormats` (checked December 2026); the web
  clients haven't been checked for them.
- Live: quality is measured only from the replies that come well faster than the stream is made, so it
  settles more slowly than for a video. Premieres take the same path as live streams but haven't been
  tried (none was playing when looked for), nor has a broadcast's end.
- Quality adapts among the formats the caller passes, whatever their codecs; the caller decides which the
  device decodes well. A switch down still plays out what is already queued.
- No PO token generation: one is sent when the caller has it. Clients whose SABR addresses require
  attestation stop with an error saying so. None of the clients tried did, with `n` solved (December 2026).
- Only `n` is solved; YouTube's signature challenge (`sig`) isn't needed, as SABR addresses aren't signed
  with it.
- A gzip-compressed segment reaches Kodi only once all of it has arrived.
- Brotli-compressed segments and encrypted formats are refused.
