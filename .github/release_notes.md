GTA6 Custom Radio adds your own **Custom** station to GTA VI's radio wheel (PC, game version 1.0.2.1, VISE).
Play your own music (MP3, FLAC, WAV, OGG), YouTube / YouTube Music playlists, or Spotify on it.

### New in 1.5.0

- **Songs play at the same loudness (ReplayGain).** Quiet and loud songs in your music folder and your
  YouTube playlists are evened out, so no song is hard to hear and none blasts. Custom uses a song's
  ReplayGain tag when it has one, otherwise it measures the song once in the background and remembers the
  result (`loudness.txt`). A limiter keeps songs that are turned up from distorting. Spotify already does
  this itself. Fixes issue #14 (a ReplayGain function), requested by Mr-Zenix.

  **To change it:** close the game, open `plugins\gta6-custom-radio\radio.ini` in Notepad and change:
  - `level_target=-12`: how loud songs are brought, in LUFS. Higher is louder (`-10`), lower is quieter
    (`-16`).
  - `level_mode=track`: or `album`, to keep the loud and quiet songs of an album that has album
    ReplayGain tags.
  - `level_songs=1`: `0` turns it off.

  See "Song loudness" in `README.txt`.
- **The DJ's end-of-song lines are muted reliably again.** 1.4.0 could let one play now and then. Horns,
  car alarms and sirens still play normally. Follow-up to issue #13 (car horn doesn't play sound on
  Custom), reported by xRunePT.

**Updating from 1.4.0:** replace `gta6-custom-radio.asi`. The new settings are added to your `radio.ini`
automatically. Updating from an older version: also replace `dj-index.lsix` in `plugins\gta6-custom-radio\`.

### New in 1.4.0

- **Other cars and places can play Custom** (thanks to Switchbladd, PR #11). Other drivers, shops, bars and
  parked cars sometimes pick Custom and play your music. `world_share` sets how often (default `10`, in
  percent), `world_genre` can give Custom a genre instead, and `world_genre=none` turns it off. Needs the
  in-game sound (`game_sound=1`).

  **To change how often:** close the game, open `plugins\gta6-custom-radio\radio.ini` in Notepad, find
  `world_share=10` and change the number to the percent you want (`5` = rarely, `25` = about 1 in 4,
  `50` = about half, `100` = every car and place that picks a station). Save and start the game. To turn
  it off, change `world_genre=any` to `world_genre=none`. See "How often other cars play Custom" in
  `README.txt`.
- **Loud songs no longer distort** with `music_boost` at high volume (thanks to Switchbladd, PR #11). The
  limiter now briefly turns loud peaks down instead of bending the sound.
- **YouTube songs that weren't downloaded yet play again** (thanks to gcardoso93, PR #10). YouTube started
  refusing the old way of fetching them (HTTP 403), so only cached songs played. Controls also keep working
  while a song loads, YouTube sources start faster and scrubbing ahead no longer restarts the download.
- **Custom plays your music on vodka** and other runners that decode the game's audio on their own threads
  (thanks to JaredWogan, PR #12). Before, you heard the game's own song with your song's name on the wheel.
  Fixes issue #15 (the game's radio music doesn't get replaced), reported by il0s-yes.
- **Horns, car alarms and sirens are heard while Custom plays.** The DJ silencer was muting them: part of
  its list was the game's horn and alarm sounds, not the DJ. Only the DJ's own end-of-song lines are
  silenced now. Fixes issue #13 (car horn doesn't play sound on Custom), reported by xRunePT.

**Updating from 1.3.4:** replace `gta6-custom-radio.asi`, and replace `dj-index.lsix` in
`plugins\gta6-custom-radio\` with the new one. The new settings are added to your `radio.ini` automatically.

### 1.3.4 (hotfix)

- **The volume on the radio wheel controls Spotify again.** Switching sources quickly could leave Spotify
  playing at full volume straight from the app, out of reach of the wheel's volume.
- **Turning the car radio off and on again on Custom plays your music.** Before, the game's own song could
  play instead when the radio came back on partway through a song.
- **A pause ends when you switch the music source or turn the radio back on**, so Custom doesn't stay
  silent. Pressing play still works too.

**Updating from 1.3.3:** replace `gta6-custom-radio.asi`. Nothing else changes.

### 1.3.3 (hotfix)

- **Custom is louder.** I noticed the music got quieter after the previous version: with the in-game sound
  (`game_sound=1`), the game plays Custom at its own radio level, which is lower than the mod's own player.
  Custom now gets +6 dB through the game, with a limiter so loud songs don't distort. Change it with
  `music_boost` in `radio.ini` (higher = louder, `0` = off).

**Updating from 1.3.2:** replace `gta6-custom-radio.asi`. The new setting is added to your `radio.ini` automatically.

### 1.3.2 (hotfix)

- **Works on Larp-Nerr V4.1.** The mod now finds the game when Nerr's "no vignette when aiming or moving
  fast" option is on. Before, it couldn't, and the game got stuck on a black screen while loading.
  Fixes issue #8 (black screen on Larp-Nerr v4.0+), reported by xRunePT.
- **Spotify no longer picks up other apps' players.** Apps that show web pages inside themselves (like the
  OBS replay viewer, Discord or Teams) were taken for the Spotify web player. They're ignored now, so the
  Spotify source opens the Spotify app as it should.

**Updating from 1.3.1:** replace `gta6-custom-radio.asi`. Nothing else changes.

### 1.3.1 (hotfix)

- **DualSense / DualShock 4 buttons now work with the mod when another Xbox-style controller is present**,
  such as the virtual one from `vise-mnk.asi` (bundled with VISE). Before, the mod only read that virtual
  controller, so buttons like Square on the radio wheel did nothing. Fixes issue #7 (DualSense buttons and M&K break
  with vise-mnk on Larp), reported by gcardoso93.
- **Larp users:** rename `plugins\vise-mnk.asi` to `vise-mnk.asi.off`. Larp has its own mouse-and-keyboard
  controls (F10 → Controls), and vise-mnk adds a second set on top, which makes mouse, keyboard and
  controller input act strangely. Updating VISE may put the file back; rename it again if so. Also from
  issue #7, reported by gcardoso93.

**Updating from 1.3.0:** replace `gta6-custom-radio.asi`. Nothing else changes.

### 1.3.0 fixes

- With VISE's overlay off, the fallback window now shows the controls box and source-name notification.
- Starting the game no longer pauses Spotify just because it was the last source. A manual pause in Spotify is respected.
- Selecting Spotify clears its mixer mute. If the desktop app was turned down for capture, the mod tries to reset it to full volume on exit and recover it after an interrupted capture.
- Settings and YouTube comments refer to the configured source and volume controls instead of assuming Xbox buttons.

### 1.3.0 additions

- **Your own logo on the radio wheel** (thanks to Switchbladd): put a square picture named `logo.png` (ideally 256x256; PNG, JPG, BMP, GIF or TIFF) in `plugins\gta6-custom-radio\` next to `radio.ini` and restart the game. Delete it to go back to the normal logo.
- **In-game audio for Custom:** your files, YouTube and Spotify desktop can sound like the game's car radio, with direction, distance and muffling.
- **World radios and speakers** can play Custom, with song info, a logo, progress and playback controls in supported speaker menus.
- **Music-only Custom** in game-audio mode: no ads or talk, plus silencing for matching DJ intros and outros.
- **Spotify desktop capture** on supported Windows builds, with automatic level balancing and a `spotify_boost` setting.
- **Direct PlayStation input** for DualSense, DualSense Edge and DualShock 4 (thanks to Switchbladd), with PlayStation button names on screen and in settings.
- **Directional sound in the mod's own player:** `game_sound=0` keeps the mod's output, with added playback from nearby world radios.

**PlayStation button names:** with a DualSense, DualSense Edge or DualShock 4, the controls box shows
Cross / Circle / Square / Triangle and L1 / R1 / L2 / R2 automatically. To always show them (for example
with DSX or DS4Windows), open `radio.ini`, change `button_names=auto` to `button_names=playstation`, and
restart the game. `button_names=xbox` always shows Xbox names.

**Updating to 1.3.0:** Replace `gta6-custom-radio.asi`. Copy `custom-index.lsix` and `dj-index.lsix`
to `plugins\gta6-custom-radio\` next to `radio.ini`. Keep your settings, music and YouTube links.
Use `game_sound=0` for direct playback with the Spotify web player.

See `README.txt` in the zip for setup, settings and known limitations.

### New in 1.2.0
- **YouTube and YouTube Music:** put playlist, album or video links in `youtube.txt`; each becomes a
  music source on Custom, with song info, progress bar, scrubbing, next / previous and shuffle.
  The tools it needs (yt-dlp, deno, ffmpeg) are downloaded on first use; songs are cached after they play.
- **Spotify** (desktop app or web player): controlled from the game with all the usual controls,
  song info, progress bar, volume and the fade outside the car. No login or Premium needed.
- **Music sources:** switch between Local Music, Spotify and your YouTube links with **X** on the
  radio wheel; Custom remembers the last one.
- **Controls box:** the controller buttons in the bottom-left corner while the radio wheel is open.
- Overlay text in a cleaner font, sized to your screen.

If Spotify isn't picked up, see Troubleshooting in `README.txt` (Windows' NPSMSvc service).
YouTube playback uses yt-dlp, which YouTube's terms of service don't allow; use it at your own risk.

### 1.1.2 (hotfix)
- The progress and volume bars are now drawn inside the game through VISE's overlay, so they show up
  in recordings and clips. Needs `enable_overlay = true` in `vise.ini`; without it they fall back to
  the old see-through window.
- LT / RT button prompts at the ends of the progress bar.
- Other plugins that draw with VISE's overlay (like `speedometer.asi`) and `.luau` scripts keep working.

### 1.1.1 (hotfix)
- Fixed: Custom stopped when you got out of the car with the engine still running. It now stays on
  and fades with distance, like the game's radio. Fixes issue #1 (song keeps playing after leaving the
  car with the engine on), reported by gcardoso93.

### New in 1.1.0
- **Song title and artist** on the radio wheel, from your files' tags (thanks to gcardoso93).
- **Progress bar** under the song info while the wheel is open, with your place in the song and its length.
- **Scrubbing:** hold D-pad Left, then RT / LT (half press = 1 s steps, full press = 5 s).
- **Volume on the radio wheel:** Y / B with the wheel open, for Custom and for the game's stations
  (separate from the Media volume setting), with a volume bar that fades out.
- Getting out of the car: the music now stays on and fades with distance, like the game's radio.
- Custom stays silent while the car radio is turned off.
- Fixed a crash after loading a save (thanks to gcardoso93).

The progress and volume bars need `enable_overlay = true` in `vise.ini` to appear in recordings.

**Install:** unzip, then copy the `plugins` folder into the folder that holds your runner `.exe`
(for Larp that's `Larp\bin\`). Full instructions and every setting are in `README.txt`.

Built on [GTA6-FM](https://github.com/mastersword64/GTA6-FM) by mastersword64. Runs on [VISE](https://github.com/letilav0/VISE).
