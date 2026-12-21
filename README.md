# inputstream.sabr

A Kodi InputStream add-on that plays YouTube's SABR (server ABR) streams, kept apart from the YouTube add-on
([anxdpanic/plugin.video.youtube](https://github.com/anxdpanic/plugin.video.youtube)).

YouTube gives some clients, including the signed-in TV client, only a `serverAbrStreamingUrl` and no direct
stream addresses. Kodi can't play those on its own. inputstream.sabr speaks the SABR protocol, demuxes the
fragmented MP4 or WebM it carries, and hands Kodi ready audio and video packets.

**Status:** Kodi 20 (Nexus) backport. The upstream add-on plays public videos from the app clients' SABR
addresses: H.264, AV1 and VP9 video (up to 2160p60, SDR or HDR10) with AAC or Opus audio, with seeking and
pausing, adaptive quality, and a choice of audio tracks; captions come from the calling add-on as subtitle
files. See [the limits](docs/DESIGN.md#limits-of-this-version) and [the fork maintenance guide](docs/FORK.md).

## Installing

Build it as [docs/BUILDING.md](docs/BUILDING.md) describes, using this fork's Kodi 20 reference from
[docs/FORK.md](docs/FORK.md), copy the `inputstream.sabr` folder into Kodi's
`addons` folder (on Linux x86_64, CI's zip works too), restart Kodi, and enable it under
Settings > Add-ons > My add-ons > VideoPlayer InputStream.

## Using it from another add-on

Set the ListItem's path to the player response's `streamingData.serverAbrStreamingUrl`, choose inputstream.sabr,
and pass these properties:

| Property | Required | Value |
|---|---|---|
| `inputstream.sabr.ustreamer_config` | yes | `playerConfig.mediaCommonConfig.mediaUstreamerRequestConfig.videoPlaybackUstreamerConfig`, base64 as YouTube gives it |
| `inputstream.sabr.audio_format` | yes | the audio format as `itag:lastModified`, with `:xtags` when the format has them |
| `inputstream.sabr.video_format` | yes | the video format, the same way |
| `inputstream.sabr.client_name` | yes | the InnerTube client's numeric id (3 for ANDROID, 5 for IOS, ...) whose player response this is |
| `inputstream.sabr.client_version` | yes | that client's version |
| `inputstream.sabr.video_formats` | no | video formats to adapt among, comma-separated, each `itag:lastModified[:xtags]\|bitrate\|width\|height`, including `video_format` (the one playback starts with); codecs may mix |
| `inputstream.sabr.audio_tracks` | no | audio formats, comma-separated, each `itag:lastModified[:xtags]\|trackId\|language\|flags\|name[\|bitrate]`: YouTube's `audioTrack.id` (empty for a video with one track), its language, flags any of `d` (default), `o` (original), `u` (dubbed), the display name percent-encoded, and the format's bitrate; several formats of a track (other qualities or codecs) share its id; including `audio_format` (the format playback starts with) |
| `inputstream.sabr.max_bandwidth` | no | the most bandwidth the quality choice may use, bits per second, to limit data use |
| `inputstream.sabr.po_token` | no | a PO token, base64 |
| `inputstream.sabr.reload_url` | no | an `http://` or `https://` address the add-on GETs for a fresh player response; see [Reloads](#reloads) |
| `inputstream.sabr.player_url` | no | the address of the player script the player response was issued with, to solve the address's `n`; see [Addresses with `n`](#addresses-with-n) |
| `inputstream.sabr.user_agent` | no | the User-Agent to send; use the client's own |

```python
item = xbmcgui.ListItem(path=streaming_data['serverAbrStreamingUrl'])
item.setProperty('inputstream', 'inputstream.sabr')
item.setProperty('inputstream.sabr.ustreamer_config', ustreamer_config)
item.setProperty('inputstream.sabr.audio_format', '140:1742703825691241')
item.setProperty('inputstream.sabr.video_format', '299:1742740964406625')
item.setProperty('inputstream.sabr.client_name', '3')
item.setProperty('inputstream.sabr.client_version', '20.10.38')
xbmcplugin.setResolvedUrl(handle, True, item)
```

With `video_formats`, the add-on picks the quality as it plays: the tallest format within 80 % of its
measured bandwidth and no taller than the display, the cheapest of several that tall (so VP9 or AV1 over
H.264), switching down at once and up once 10 seconds are held. Pass only formats the device decodes well.
With `audio_tracks`, Kodi lists every track as an audio stream and the add-on switches when the viewer picks
another; given several formats of a track with their bitrates, it picks the best within the other 20 %,
keeping that quality when the track changes. Formats of different codecs and containers can be mixed in
both.

Captions aren't carried over SABR: pass YouTube's caption tracks as subtitle files with
`ListItem.setSubtitles`, which Kodi plays alongside any InputStream. Ask for WebVTT by setting `fmt=vtt` in a
caption track's `baseUrl` (replacing the `fmt` it names), and name each file `<anything>.<language>.vtt` so
Kodi shows its language.

### Reloads

A stream address expires a few hours after its player response, and YouTube can ask for a fresh player
response at any time. Without `reload_url` either one ends playback. With it, the add-on GETs that address,
adding `reason=expired` (the address expires within a minute, or requests to it keep failing) or
`reason=requested` (the server asked), and `token=` with the server's reload token when it sent one, to pass
as the player request's `playbackContext.reloadPlaybackContext.reloadPlaybackParams.token`. Answer with
`200 OK` and a form-encoded body from a fresh player response of the same client:

```
url=<serverAbrStreamingUrl, percent-encoded>&ustreamer_config=<videoPlaybackUstreamerConfig>[&po_token=<base64>]
```

Playback goes on from where it is. A plugin can serve this from a small HTTP server on `127.0.0.1` for the
length of the playback, as [tools/play.py](tools/play.py) does.

Leave out YouTube's ultra-low formats, itags 597 and 598 (144p video) and 599 and 600 (about 30 kbit/s
audio): they are listed in `adaptiveFormats`, but YouTube refuses a SABR request that selects one. The add-on
gets past a refused format by dropping it and going on with the one nearest its bitrate, but each costs a
request, and a stream with no other format left stops.

Live streams and premieres play too: pass the live player response's `serverAbrStreamingUrl` and formats the
same way. Playback starts at the live edge, and Kodi's timeshift bar covers the stream's DVR window. Live
streams carry AAC audio only.

The formats can be fragmented MP4 (`video/mp4` with `avc1` or `av01`, `audio/mp4` with `mp4a` or `ec-3`) or
WebM (`video/webm` with `vp9`, `audio/webm` with `opus`), each stream in either. The stream address is tied
to the IP address that asked for the player response, so the request has to come from the same device.
[tools/play.py](tools/play.py) is a working example.

### Addresses with `n`

The web and TV clients' SABR addresses carry an `n` parameter, and googlevideo refuses them (HTTP 403) until
`n` is replaced by what YouTube's player script computes from it. Pass `player_url`, the address of that
player script, and the add-on solves `n` itself before the first request and after every reload, with
yt-dlp's solver ([yt-dlp-ejs](https://github.com/yt-dlp/ejs)) running in an embedded JavaScript engine
([QuickJS-ng](https://github.com/quickjs-ng/quickjs)). For the TV client that is the `tv-player-ias-tcl.js`
of the player version the TV page loads; for a web client, the page's `PLAYER_JS_URL`.

Reading a new player version is slow on a small device, about a minute on a Vero V, and Kodi shows a notice
while it happens; it is kept in the add-on's profile folder, so later playbacks with that version solve `n` in
a second or two. The player request itself must carry the same player's `signatureTimestamp` (all of its
digits, 8 for a tcl player) in `playbackContext.contentPlaybackContext`, or YouTube answers with addresses
that are refused whatever `n` becomes. App clients (Android, iOS, visionOS) carry no `n` and need no
`player_url`.

## Layout

| Folder | Holds |
|---|---|
| `inputstream.sabr/` | the add-on's `addon.xml` template, its English strings (`resources/language`) and yt-dlp's `n` solver (`resources/ejs`, updated with `tools/update-ejs.py`) |
| `src/` | the add-on: protocol, MP4 parsing and buffering in plain C++ (`sabr_core`), Kodi's API in `src/kodi/` |
| `tests/` | googletest suites for `sabr_core`, one file per module, plus pytest coverage of upstream-release synchronization |
| `scripts/` | release synchronization automation; see [docs/FORK.md](docs/FORK.md#upstream-release-synchronization) |
| `tools/` | `vero-build.sh` (build, test and install on a device over ssh), `play.py` (play a video through the add-on) |
| `docs/` | [BUILDING.md](docs/BUILDING.md): upstream building and testing; [FORK.md](docs/FORK.md): this fork's CI and releases; [DESIGN.md](docs/DESIGN.md): how it works |
| `research/` | the findings and probe scripts that led here; see its README |

## License

GPL-2.0-or-later; see [LICENSE](LICENSE). Built in: QuickJS-ng (MIT,
[resources/licenses/quickjs-ng.txt](inputstream.sabr/resources/licenses/quickjs-ng.txt)), and yt-dlp-ejs
(Unlicense, bundling astring under MIT and meriyah under ISC, their licences in the scripts' headers).
