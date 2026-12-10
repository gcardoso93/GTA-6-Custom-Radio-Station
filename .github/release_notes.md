GTA6 Custom Radio adds your own **Custom** station to GTA VI's radio wheel (PC, game version 1.0.2.1, VISE).
Play your own music (MP3, FLAC, WAV, OGG), YouTube / YouTube Music playlists, or Spotify on it.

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
- **Spotify no longer picks up other apps' players.** Apps that show web pages inside themselves (like the
  OBS replay viewer, Discord or Teams) were taken for the Spotify web player. They're ignored now, so the
  Spotify source opens the Spotify app as it should.

**Updating from 1.3.1:** replace `gta6-custom-radio.asi`. Nothing else changes.

### 1.3.1 (hotfix)

- **DualSense / DualShock 4 buttons now work with the mod when another Xbox-style controller is present**,
  such as the virtual one from `vise-mnk.asi` (bundled with VISE). Before, the mod only read that virtual
  controller, so buttons like Square on the radio wheel did nothing. Thanks to gcardoso93 for reporting it.
- **Larp users:** rename `plugins\vise-mnk.asi` to `vise-mnk.asi.off`. Larp has its own mouse-and-keyboard
  controls (F10 → Controls), and vise-mnk adds a second set on top, which makes mouse, keyboard and
  controller input act strangely. Updating VISE may put the file back; rename it again if so.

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
  and fades with distance, like the game's radio.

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
