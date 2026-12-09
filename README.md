# GTA6 Custom Radio

Your own radio station on GTA VI's radio wheel (PC, game version 1.0.2.1, VISE).

GTA6 Custom Radio adds a **Custom** station to the radio wheel that plays your own music (MP3, FLAC,
WAV, OGG) while you drive: put your favourite songs in the `music` folder and pick Custom.
**Spotify** (desktop app or web player) and **YouTube / YouTube Music** playlists get stations of
their own next to it, and if you like, you can add more stations from folders of songs. Custom has its
own name on the wheel. By default it uses the game's own sound engine,
so it sounds like a car radio, and speakers in the world can play it too.

**[Download the latest release](https://github.com/kunaiss/GTA-6-Custom-Radio-Station/releases/latest)**

![The Custom station, named "My Playlist", on the radio wheel](docs/screenshot.png)

## Credits

This mod is a PC/VISE port of **GTA6-FM** by **mastersword64**, originally a PS5 mod:
https://github.com/mastersword64/GTA6-FM

It's built on his work: the idea, the radio-wheel approach and the music player design all come
from GTA6-FM. The audio decoders (dr_mp3, dr_flac,
dr_wav by David Reid, stb_vorbis by Sean Barrett) come with his project.
It runs on **VISE** by letilav0: https://github.com/letilav0/VISE

### Contributors

| | Contribution |
| :--- | :--- |
| [mastersword64](https://github.com/mastersword64) | [GTA6-FM](https://github.com/mastersword64/GTA6-FM): the original PS5 mod this is built on |
| [letilav0](https://github.com/letilav0) | [VISE](https://github.com/letilav0/VISE): the script extender and SDK the mod runs on |
| [kunaiss](https://github.com/kunaiss) | GTA6 Custom Radio: the PC/VISE port |
| [gcardoso93](https://github.com/gcardoso93) | Song title and artist on the radio wheel, and the fix for a crash after loading a save |
| [Switchbladd](https://github.com/Switchbladd) | Your own logo, in-game audio, world radios and speakers, Spotify through the game and direct PlayStation controller support |

---

## Requirements

- GTA VI **1.0.2.1** on a PC runner that VISE supports (Larp / CNF-Larp, LARPSLOP, VIctory,
  ReVIctory, Vesper)
- **VISE** installed: `xinput1_4.dll`, `vise_core.dll` and a `plugins` folder next to your runner `.exe`

## Install

1. Download `GTA6-Custom-Radio.zip` from the [releases](https://github.com/kunaiss/GTA-6-Custom-Radio-Station/releases/latest) and unzip it.
2. Copy the `plugins` folder from the zip into the folder that holds your runner `.exe`
   (for Larp that's `Larp\bin\`). It merges with the `plugins` folder that's already there.
   You should end up with:

   ```
   <runner folder>\plugins\gta6-custom-radio.asi
   <runner folder>\plugins\gta6-custom-radio\radio.ini
   <runner folder>\plugins\gta6-custom-radio\custom-index.lsix
   <runner folder>\plugins\gta6-custom-radio\dj-index.lsix
   <runner folder>\plugins\gta6-custom-radio\music\
   <runner folder>\plugins\gta6-custom-radio\stations\
   ```

3. Put your music in `plugins\gta6-custom-radio\music\`. Sub-folders are fine.
4. Start the game, get in a car, open the radio wheel and pick the new station.
5. Optional: more stations of your own (a folder each, Spotify, YouTube playlists); see
   [Your stations](#your-stations).

**Updating:** replace `gta6-custom-radio.asi` and copy `custom-index.lsix` and `dj-index.lsix` into
`plugins\gta6-custom-radio\`. Keep your own `radio.ini`;
settings added in newer versions are appended to your `radio.ini` automatically.

**Coming from the earlier test version (`gta6-fm.asi`):** delete `plugins\gta6-fm.asi`. The first
time the game starts, your `plugins\gta6-fm` folder (settings and music) is moved to
`plugins\gta6-custom-radio` automatically. The mod stays off while the old `gta6-fm.asi` is still there.

**Uninstalling:** delete `plugins\gta6-custom-radio.asi` and the `plugins\gta6-custom-radio` folder.
The mod doesn't change any game files or saves; everything happens in memory while the game runs.

---

## How to use

- **Pick Custom on the radio wheel** in any car to hear your music. Pick another station to switch back.
- **Spotify and YouTube** each get their own station next to Custom, and you can add more stations
  from folders if you like; see [Your stations](#your-stations).
- Custom **pauses** when you pause the game or switch away from the game window, and resumes where
  it left off.
- **Getting out of the car:** the music stays on while the car's radio does, like the game's radio
  (the game turns the radio off when you get out normally; double-tap the exit button to leave the
  engine and radio running).
- **Speakers in the world** tuned to Custom play your music too; see [Through the game's own sound](#through-the-games-own-sound).
- **Your own logo** on the wheel: drop a `logo.png` in the mod's folder; see [Your own logo](#your-own-logo).
- **PlayStation button names** on screen: see [PlayStation button names](#playstation-button-names).
- **Turning the car radio off** silences Custom too, and its buttons stop working until the radio is on again.
- After you **load a save**, the game usually puts your car back on Custom (or the station of yours
  you had) by itself. If it doesn't, pick it on the wheel again.

### Controls (defaults)

| Action | Controller | Keyboard |
| :--- | :--- | :--- |
| Next song | RB + A | End |
| Previous song (restarts the song if more than 3 s in) | RB + B | Home |
| Pause / play | RB + X | Pause |
| Scrub forward / back | Hold D-pad Left, then RT / LT | (not set) |
| Volume up / down, with the radio wheel open | Y / B | |
| Next music source, only with `separate_stations=0` (otherwise each source is its own station) | X | Page Down (Page Up = previous) |
| Custom volume up / down | (not set) | `]` / `[` |
| Custom on / off without the wheel | (not set) | F8 |

The song, pause and scrub buttons only work while Custom (or another station of yours) is playing, in
your car or from a speaker near you, so they don't get in the way of the game's own controls.

**PlayStation controllers** (DualSense, DualSense Edge, DualShock 4) work directly, without DSX or
DS4Windows. Their buttons: RB = R1, LB = L1, A = Cross, B = Circle, X = Square, Y = Triangle,
RT / LT = R2 / L2, View = Create, Menu = Options. The controls box and the scrub hints show the names of
the controller you use (`button_names` in `radio.ini`).

**Scrubbing:** hold **D-pad Left**, then press **RT** to go forward or **LT** to go back. A half press
moves 1 second at a time, for precise seeking; a full press moves 5 seconds at a time. Keep the
trigger held to keep moving.

**Volume on the radio wheel:** while the radio wheel is open, **Y** turns the volume up and **B**
turns it down, 5 at a time (hold to keep going). It works on every station:

- On **Custom** it changes Custom's volume.
- On any **game station** it changes the volume of the game's radio stations, separately from the
  game's own Media volume setting (TV and other sounds aren't affected).

Volume uses Y / B because **A** on the radio wheel is the game's own "Turn Off" button. Both volumes go
back to their starting values (`volume` and `game_radio_volume`) when the game restarts.

### Your music

Custom plays the music files in `plugins\gta6-custom-radio\music\` (MP3, FLAC, WAV, OGG).
Sub-folders are scanned too. Restart the game after adding music, because the folder is read at startup.
For more stations of your own, use the `stations\` folder instead; see [Your stations](#your-stations).

Song names come from the files' own tags (ID3 in MP3, Vorbis comments in FLAC and OGG, INFO or ID3
in WAV) and show as **Artist - Title**. A file without tags shows its file name instead. The song
playing on Custom is shown on the radio wheel under the station name, on the wheel's own title and
artist lines like the game's stations (see `song_lines`), and written to `radio.log`.

### Your stations

Most people only need **Custom**: put your favourite songs in `music\` (see [Your music](#your-music)).
Spotify and YouTube each get a station of their own next to it, and if you want more, for example a
Metal station, you can make extra stations from folders. Each one is on the radio wheel right after
Custom, like the game's own stations; to change what plays, pick another station (there's no source
button).

| Station | Its music | How to get it |
| :--- | :--- | :--- |
| **Custom** | your `music\` folder | always there |
| **Spotify** | the Spotify app or web player | on by default (`spotify=1`) |
| **One per YouTube link** | that playlist, album or video | add the link to `youtube.txt` |
| Optional: **one per folder** in `stations\` (e.g. **Metal**) | the songs in that folder | make the folder, see below |

On the wheel they come in this order: folder stations (A to Z), Spotify, then the YouTube links in
the order of `youtube.txt`. There's room for **5 stations after Custom**; `radio.log` says which ones
are left out if you have more.

#### Show or hide stations

Both files are in `plugins\gta6-custom-radio\`. Save the file and **restart the game** after a change.

| Station | To show it | To hide it |
| :--- | :--- | :--- |
| **Custom** | always shown | can't be hidden (it's the main station) |
| **Spotify** | `spotify=1` in `radio.ini` (the default) | `spotify=0` in `radio.ini` |
| **A YouTube station** | a line in `youtube.txt` with its name and link, e.g. `Chill Mix=https://music.youtube.com/playlist?list=...` | put `#` at the start of its line (the link stays saved), or delete the line |
| **A folder station** | a folder with songs in `stations\`, e.g. `stations\Metal\` (see below) | delete the folder or move it out of `stations\` |

A YouTube link without a name in front is called YouTube 1, YouTube 2, ... See
[YouTube and YouTube Music](#youtube-and-youtube-music) and [Spotify](#spotify) for more.

#### Separate stations (new) or one Custom station (as before)

`separate_stations` in `radio.ini` picks how your music sources appear:

- **`separate_stations=1` (the default, new):** every source is its own station on the wheel (Custom,
  Spotify, each YouTube link, each folder in `stations\`). Pick them like the game's stations; there's
  no source button.
- **`separate_stations=0` (as in 1.3.1 and earlier):** only **Custom** is on the wheel. Local Music,
  the folders in `stations\`, Spotify and the YouTube links are music sources inside Custom, and you
  switch between them with the source button: **X** (Square) with the radio wheel open, or
  **Page Down / Page Up**.

Showing and hiding works the same in both: `spotify=0` removes Spotify, and a `#` in `youtube.txt`
removes that link.

**Optional: more stations of your own (Metal, Chill, ...):**

1. Open `plugins\gta6-custom-radio\stations\` (the mod makes it the first time the game starts).
2. Make a folder and name it what the station should be called on the wheel, for example `Metal`.
3. Put songs in it (MP3, FLAC, WAV, OGG; sub-folders are fine).
4. Optional: put a picture named `logo.png` in the folder; it becomes the station's logo on the wheel
   (see [Logos for your stations](#logos-for-your-stations)).
5. Restart the game. **Metal** is on the wheel after Custom.

To remove the station, delete the folder (or move its songs out) and restart. An empty folder doesn't
become a station.

**Rename:** Custom's name is `station_name` in `radio.ini`; a folder station is called like its
folder; a YouTube station like the name in front of its link.

How the stations behave:

- **Each one keeps its place:** switch to another station and back, and the song you left goes on
  from where it was, in the same order (no new shuffle).
- **They all sound like real radio:** with `game_sound=1` every station is played through the game's own
  sound, so it's heard from the car when you get out and from speakers, like Custom.
- **Speakers** can be tuned to any of them and play that station's music.
- **Logo:** each station can have a picture of its own; see [Logos for your stations](#logos-for-your-stations).
  Without one it shows Custom's logo.

### On the radio wheel

- **Song title and artist:** shown under the station name while Custom plays, and they change as soon as
  the song changes.
- **Progress bar:** an orange bar under the song info, with your place in the song on the left and the
  song's length on the right, and **LT** / **RT** at its ends as a reminder of the scrub buttons. It moves as the song plays and when you scrub. It only shows while the
  radio wheel is open on Custom.
- **Volume bar:** a vertical bar under the progress bar shows the volume while you change it with Y / B,
  and fades away after a couple of seconds.
- **Controls:** a small box in the bottom-left corner lists the controller buttons while the radio
  wheel is open: on Custom, its own controls; on the game's stations, the volume buttons. It follows
  your `radio.ini`, so a button you change or turn off changes there too (`show_controls=0` hides it).

The progress bar, volume bar and controls box are drawn inside the game through VISE's overlay, so they also show up in
recordings and clips. That needs `enable_overlay = true` in `vise.ini` (VISE leaves it off unless you turn it on). Without it, the mod
draws them in a small see-through window over the game instead; then the game has to run borderless or
windowed, and the bars won't show in recordings.

### Through the game's own sound

With `game_sound=1` (the default) the game plays Custom like its own stations and the mod puts your
music in place of its songs. So Custom sounds like a real car radio: inside the car, muffled from
outside, from the car's direction, fading with distance and through walls, at the game's radio volume.
That works the same for your files, YouTube and Spotify, and for every station of yours. It needs `custom-index.lsix` next to
`radio.ini` (it comes in the zip). Without it, or with `game_sound=0`, the mod plays Custom itself as
before.

- **Speakers in the world** (portable speakers, stereos, parked cars): tune one to Custom and it plays
  your music. Its menu shows Custom's song, artist and logo, the progress bar and the controls box, and
  the song, pause and scrub controls work there too. Speakers can be tuned to your other stations as
  well. A speaker more than 40 m away doesn't keep your music running.
- **No DJ, ads or talk:** Custom plays songs only, and the DJ's lines over song intros and endings are
  silenced by matching the DJ's recordings (`dj-index.lsix`). The silencer doesn't target dialogue or
  phone calls; see [Known limitations](#known-limitations) for the shared Back Country recordings.

### YouTube and YouTube Music

1. Start the game once; the mod creates `plugins\gta6-custom-radio\youtube.txt`.
2. Put your links in it, one per line: playlists, albums or single videos, from YouTube or YouTube
   Music. You can put a name before a link: `Chill Mix=https://music.youtube.com/playlist?list=...`
3. Restart the game. Each link becomes its own station on the wheel, after Custom.

The first time, the mod downloads the free tools it needs to play YouTube (about 150 MB, once) into
`plugins\gta6-custom-radio\tools`: [yt-dlp](https://github.com/yt-dlp/yt-dlp),
[deno](https://github.com/denoland/deno) and [ffmpeg](https://github.com/yt-dlp/FFmpeg-Builds), all
from their official GitHub releases. `radio.log` shows the progress. yt-dlp updates itself at each
start, because YouTube changes often.

Everything works as with your own files: song title and artist on the wheel, the progress bar,
scrubbing, next / previous and shuffle. A song that hasn't played before takes a few seconds to start;
after it plays it's kept in `plugins\gta6-custom-radio\cache` (up to 2 GB, see `youtube_cache_mb`), so it
starts instantly next time. The mod also saves the next song ahead, and with shuffle on a link starts on a
song that's already saved, so it usually plays at once. Your `music` folder is never touched.

Playing YouTube this way uses yt-dlp, which YouTube's terms of service don't allow. Use it at your own
risk, and only with music you're allowed to listen to.

### Spotify

Pick the **Spotify** station on the wheel and the mod controls Spotify for you: play / pause, next /
previous, scrubbing, the song title and artist and the progress bar on the wheel, volume, and the fade
when you get out of the car. It works with the **Spotify desktop app** and the **web player**
(open.spotify.com) in your browser. No login or Premium is needed; Spotify just has to be open. If no
player is open when you pick the station, the mod starts the desktop app. Don't use Spotify? Set
`spotify=0` in `radio.ini` and the station is gone.

With the Spotify **desktop app** and `game_sound=1`, Spotify's sound is recorded and played through the
game like your music (car, speakers, direction, muffling, distance), while the app itself is turned almost
silent. Its level is brought to a normal music level automatically (`spotify_boost` adds or takes off dB).
This needs Windows [process loopback support](https://learn.microsoft.com/en-us/windows/win32/api/audioclientactivationparams/ne-audioclientactivationparams-audioclient_activation_type) (documented minimum build 20348).
Use `game_sound=0` for direct playback if desktop capture is unavailable or you use the web player.
The mod steers Spotify through Windows' media controls (the same ones the media keys and the media box
in quick settings use). Spotify starts when you pick it or when Custom is heard again and pauses when
Custom stops being heard; a pause you make in the Spotify app is kept until you press play there. When
you leave the Spotify station, the player is returned to full mixer volume. The mod also tries to
reset the desktop app to full volume as the game closes.

- **Web player:** Windows sets volume per app, so with the web player Y / B and the fade change your
  whole browser's volume, not just the Spotify tab. Windows also only says which browser is playing, not
  which tab, so keep other tabs quiet (or use `spotify_player=app`).
- **Scrubbing** works when the player allows it; if it doesn't, `radio.log` says so.
- **It needs Windows' media controls:** when Spotify plays, the media box with the song should appear in
  quick settings. If it doesn't, see Troubleshooting.

### Your own logo

Custom can show your own picture on the radio wheel instead of a borrowed logo:

1. Pick a picture: **square** works best (ideally **256x256**). PNG, JPG, BMP, GIF and TIFF all work;
   other sizes are resized automatically, and a non-square picture is stretched. Flat colours and bold
   shapes come out sharpest.
2. Name it **`logo.png`** (for a JPG, rename it to `logo.png` anyway, or set `custom_logo=logo.jpg` in
   `radio.ini`).
3. Put it in the mod's folder, next to `radio.ini`:

   ```
   <runner folder>\plugins\gta6-custom-radio\logo.png
   ```

4. **Restart the game.** The logo is read once when the game starts, so changing it needs a restart too.

To go back to the normal logo, delete `logo.png` (or set `custom_logo=` to empty). Nothing in the
game's files is changed: the logo takes the slot of Thrillbilly Mud Club Radio, a hidden station, so no
other station changes. It's made for GTA VI 1.0.2.1; if it can't be applied, `radio.log` says why
(lines starting with `logo:`) and Custom shows the Thrillbilly logo.

### Logos for your stations

Every station of yours (see [Your stations](#your-stations)) can have its own picture on the wheel, the
same way as Custom's `logo.png`:

- **A folder station:** put `logo.png` (or `logo.jpg`, `logo.jpeg`, `logo.bmp`) in its folder, e.g.
  `stations\Metal\logo.png`.
- **Any station, Spotify and YouTube ones too:** put a picture named like the station in the `logos`
  folder (the mod makes it the first time the game starts), e.g. `logos\Spotify.png` or
  `logos\Chill Mix.png`. The name must match the station's name on the wheel.

Square pictures work best (ideally 256x256), and **restart the game** after adding or changing one: the
game loads the radio logos when a save loads. A station without a picture shows Custom's logo.

Each picture takes the logo of a hidden station that the game loads with the radio but never shows on
the wheel, so no other station changes. There are five of those, one for each station after Custom.
The logo can't change while you play (for example to Spotify's album cover), because the game reads
the logos only when a save loads. `radio.log` lines starting with `logo:` show which picture went where.

### PlayStation button names

The controls box and the scrub hints can show PlayStation buttons (Cross, Circle, Square, Triangle,
L1 / R1, L2 / R2) instead of Xbox ones (A, B, X, Y, LB / RB, LT / RT).

- **Automatic (default):** a DualSense, DualSense Edge or DualShock 4 that the mod reads directly shows
  PlayStation names; an Xbox-style controller shows Xbox names.
- **Always PlayStation**, for example when DSX or DS4Windows makes your controller look like an Xbox one:
  1. Open `plugins\gta6-custom-radio\radio.ini` in Notepad.
  2. Find the line `button_names=auto` and change it to **`button_names=playstation`**.
  3. Save the file and restart the game.
- **Always Xbox:** `button_names=xbox`.

**Larp users:** VISE comes with `vise-mnk.asi`, which adds a virtual Xbox controller for mouse and
keyboard. Larp has its own mouse-and-keyboard controls, so rename `plugins\vise-mnk.asi` to
`vise-mnk.asi.off` (see [Troubleshooting](#troubleshooting)). The mod reads your DualSense either way.

The buttons themselves stay the same, only their names change: Cross = A, Circle = B, Square = X,
Triangle = Y, L1 / R1 = LB / RB, L2 / R2 = LT / RT. You can also write the PlayStation names when you
change buttons in `radio.ini`, for example `pad_next_track=R1+CROSS` (see
[Controller](#controller-xbox-and-playstation)).

---

## Settings (`plugins\gta6-custom-radio\radio.ini`)

Settings are read when the game starts, so **restart the game after editing**. Lines starting
with `;` are comments.

### General

| Setting | Default | What it does |
| :--- | :--- | :--- |
| `mode` | `wheel` | `wheel`: Custom is a station on the radio wheel. `hotkey`: no wheel entry, switch Custom on/off with the toggle key/button. `radio_off`: Custom plays whenever the radio wheel is set to OFF. |
| `station_name` | `Custom` | The name shown on the radio wheel. |
| `station_icon` | `0` | Logo on the wheel. `0` = default, `1`-`22` = use the logo of that wheel station (copied, that station keeps its own). The numbers follow the game's internal station order, so try a few. `-1` = the logo of Thrillbilly Mud Club Radio, a hidden station that is not on the wheel, so no other station shows the same logo; see [Your own logo](#your-own-logo). |
| `custom_logo` | `logo.png` | Your own logo for Custom: a picture with this name in `plugins\gta6-custom-radio\`. If the file is there, it replaces `station_icon`; empty = off. See [Your own logo](#your-own-logo). |
| `volume` | `35` | Starting volume, `0`-`100`. |
| `shuffle` | `1` | `1` = play Local Music in random order (each song once before any repeats), `0` = folder order. |
| `pause_when_unfocused` | `1` | `1` = pause when you switch away from the game window. |
| `play_outside_car` | `1` | `1` = Custom stays on after you get out of the car and fades with distance. |
| `outside_range` | `35` | How far away (metres) Custom can still be heard from the car. |
| `outside_volume` | `0.7` | Volume just outside the car, `0`-`1`. |
| `show_controls` | `1` | `1` = show the controls box in the bottom-left corner while the radio wheel (or a speaker's menu on Custom) is open. |
| `button_names` | `auto` | Button names on screen: `auto` (from the controller you use), `playstation` or `xbox`. |
| `separate_stations` | `1` | In wheel mode, `1` = each music source is its own station on the wheel (folders in `stations\`, Spotify, YouTube links); see [Your stations](#your-stations). `0` = one Custom station with a source button. |
| `game_sound` | `1` | In wheel mode, `1` = Custom is played by the game's own sound engine (car, speakers, outside); needs `custom-index.lsix`. `0` = the mod plays it itself (the settings for outside the car, world radios and 3D sound below apply then). |
| `mute_game_radio` | `1` | With `game_sound=0`, `1` turns the car's radio volume down while Custom plays. |
| `silence_clone` | `1` | With `game_sound=0`: `1` = Custom has no game songs of its own, so only your music plays. Leave on. (With `game_sound=1` the game plays the songs and your music replaces them.) |
| `play_from_radios`, `radio_range`, `radio_volume` | `1`, `15`, `0.8` | With `game_sound=0`: world radios tuned to Custom play your music from where they stand (range in metres, level next to them). |
| `spatial_sound`, `car_muffle` | `1`, `0.5` | With `game_sound=0`: sound from outside comes from its direction and is muffled behind you, far away and through the car (`car_muffle` 0-1). |
| `song_lines` | `1` | `1` = show the song title and artist on the radio wheel's own song lines (the smaller text under the station name), like the game's stations. Needs `custom_text=1`. |
| `show_song` | `1` | `1` = also put the song in Custom's name on the wheel, as `wheel_text` says. Needs `custom_text=1`. |
| `wheel_text` | `"{station}"` | Custom's name on the wheel while a song plays. `{station}` = `station_name`, `{title}` and `{artist}` come from the file's tags, `{song}` = `Artist - Title`, `~n~` starts a new line. With `song_lines=0`, try `"{station} \| {song}"` or `"{station}~n~{title}~n~{artist}"`. |
| `song_max_chars` | `40` | Longest title, artist or song on the wheel, in characters; longer names end in `...`. `0` = no limit. |
| `custom_text` | `1` | `1` = Custom has its own name. `0` = safe mode: Custom shows a hidden station's name instead (use only if the game has trouble loading). |

### Radio wheel

| Setting | Default | What it does |
| :--- | :--- | :--- |
| `song_bar` | `1` | `1` = show the progress bar under the song info while the wheel is open. |
| `bar_x`, `bar_y` | `0.4490`, `0.2800` | Where the progress bar starts, as a fraction of the game window (`0.5` = middle). |
| `speaker_bar_x`, `speaker_bar_y` | `0.4490`, `0.2800` | Optional position of the progress bar under a speaker menu, as fractions of the game window. |
| `bar_width`, `bar_height` | `0.0940`, `0.0042` | Size of the progress bar, as a fraction of the game window. |
| `bar_text` | `0.0190` | Height of the times next to the bar, as a fraction of the window height. |
| `bar_color` | `FF8C00` | Colour of the bar, `RRGGBB` (or `RRGGBBAA`). |
| `wheel_volume` | `1` | `1` = Y / B change the volume while the radio wheel is open. |
| `pad_wheel_vol_up`, `pad_wheel_vol_down` | `Y`, `B` | The volume buttons on the wheel. Avoid `A` (the game's "Turn Off"). |
| `volume_step` | `5` | How much each press changes the volume. |
| `game_radio_volume` | `100` | Starting volume of the game's radio stations, `0`-`100`. |
| `vol_bar_height` | `0.085` | Height of the volume bar, as a fraction of the window height. |
| `vol_bar_seconds` | `2` | How long the volume bar stays after the last press before it fades. |

### Stations, YouTube and Spotify

| Setting | Default | What it does |
| :--- | :--- | :--- |
| `pad_wheel_source` | `X` (Square) | With `separate_stations=0`: next source while the radio wheel or speaker menu shows Custom. |
| `pad_next_source`, `pad_prev_source` | (empty) | With `separate_stations=0`: controller combos to switch source at any time, e.g. `LB+RIGHT`. |
| `key_next_source`, `key_prev_source` | `PGDN`, `PGUP` | With `separate_stations=0`: keyboard keys to switch source. |
| `youtube_auto_download` | `1` | `1` = download yt-dlp, deno and ffmpeg when needed. `0` = put `yt-dlp.exe`, `deno.exe` and `ffmpeg.exe` in the `tools` folder yourself. |
| `youtube_auto_update` | `1` | `1` = update yt-dlp at each start. |
| `youtube_cache_mb` | `2048` | Size of the YouTube song cache in MB (`0` = no cache). |
| `spotify` | `1` | `1` = a Spotify station on the wheel (with `separate_stations=0`: a Spotify source on Custom). `0` = no Spotify. |
| `spotify_player` | `auto` | `auto` = the desktop app if it's open, else a browser. `app` or `browser` to use only one. |
| `spotify_launch` | `1` | `1` = start the Spotify app when you pick the source and no player is open. |
| `spotify_boost` | `0` | Extra loudness for Spotify through the game, in dB (`3` = louder, `-3` = quieter), on top of its automatic level. |

### Scrubbing

| Setting | Default | What it does |
| :--- | :--- | :--- |
| `pad_scrub_hold` | `LEFT` | Button to hold while pressing RT / LT to scrub. |
| `scrub_step_seconds` | `5` | Seconds per step at full trigger press (a half press is always 1 second). |
| `key_scrub_fwd`, `key_scrub_back` | (empty) | Keyboard keys for scrubbing (held keys repeat), e.g. `0x27` / `0x25` for the arrow keys. |

### Keyboard

Values: `F1`-`F12`, `PGUP`, `PGDN`, `HOME`, `END`, `INSERT`, `DELETE`, `PAUSE`, `NUMPLUS`, `NUMMINUS`,
a letter or digit, `[` `]` `-` `=` `,`, or a key code like `0x77`. Leave empty to turn a key off.

| Setting | Default | Action |
| :--- | :--- | :--- |
| `key_next_track` | `END` | Next song |
| `key_prev_track` | `HOME` | Previous song |
| `key_pause` | `PAUSE` | Pause / play |
| `key_vol_up` | `]` | Volume up |
| `key_vol_down` | `[` | Volume down |
| `key_shuffle` | (empty) | Shuffle on / off |
| `key_toggle` | `F8` | Custom on / off (mainly for `hotkey` mode) |

### Controller (Xbox and PlayStation)

Values: buttons joined with `+`: `RB` `LB` `A` `B` `X` `Y` `UP` `DOWN` `LEFT` `RIGHT` `BACK` `START` `LS` `RS`
(for example `RB+A` or `LB+UP`), or the PlayStation names `R1` `L1` `CROSS` `CIRCLE` `SQUARE` `TRIANGLE`
`OPTIONS` `CREATE` (or `SHARE`) `L3` `R3` (for example `R1+CROSS`). Leave empty to turn a button combo off.

| Setting | Default | Action |
| :--- | :--- | :--- |
| `pad_next_track` | `RB+A` | Next song |
| `pad_prev_track` | `RB+B` | Previous song |
| `pad_pause` | `RB+X` | Pause / play |
| `pad_vol_up` | (empty) | Volume up |
| `pad_vol_down` | (empty) | Volume down |
| `pad_shuffle` | (empty) | Shuffle on / off |
| `pad_toggle` | (empty) | Custom on / off (mainly for `hotkey` mode) |

---

## Files the mod writes

- `plugins\gta6-custom-radio\radio.log`: what the mod did this session (also mirrored into VISE's `vise.log`).
  Include it when reporting a problem.
- `plugins\gta6-custom-radio\state.ini`: remembers whether your last station was Custom, and Custom's
  last music source. Safe to delete.
- `plugins\gta6-custom-radio\youtube.txt`: your YouTube links.
- `plugins\gta6-custom-radio\tools\`: yt-dlp, deno and ffmpeg (only if you use YouTube).
- `plugins\gta6-custom-radio\cache\`: YouTube songs kept after they play. Safe to delete at any time.

`custom-index.lsix` and `dj-index.lsix` come with the mod (it only reads them): fingerprints of the game's
radio songs and of the DJ's recordings, no audio.

## Known limitations

- If a real Back Country radio near you plays the very same song as Custom at the same time, the two can
  occasionally swap (that radio plays your music, Custom the original song) until the song ends.
- A real Back Country radio right next to Custom loses its DJ lines while Custom plays near you (Custom's
  DJ is Back Country's DJ: the same recordings).
- The first fraction of a second of some Custom songs can be the game's original song, before the mod
  recognizes it.
- The Spotify web player isn't captured. Set `game_sound=0` for direct browser playback.
- At speakers, Custom follows the game's own radio volume (low / medium / high); Custom's volume applies
  on top.
- `custom-index.lsix` and `dj-index.lsix` are made for GTA VI 1.0.2.1 (see `tools/` to make them again).
- At most 5 stations after Custom (each one can have its own logo). Their logos can't change while you
  play, e.g. to the song's album cover: the game loads the radio logos only when a save loads.

## Troubleshooting

- **Larp: controller buttons or mouse and keyboard act strangely:** rename `plugins\vise-mnk.asi` to
  `vise-mnk.asi.off` and restart the game. vise-mnk comes bundled with VISE and turns the keyboard into
  a virtual Xbox controller, but Larp already has its own mouse-and-keyboard controls (F10 → Controls),
  so the game gets both at once. Updating VISE may put the file back; rename it again if so.
- **Custom isn't on the wheel:** get out of the car and back in. Check `radio.log` for lines starting with `wheel:`.
- **A station of yours is missing:** a folder station needs songs in its folder; check the lines
  starting with `custom-radio: station folder` and `separate stations` in `radio.log`. Only 5 fit after Custom.
- **A station's picture doesn't show:** check that the file is named like the station on the wheel (for
  `logos\`) or `logo.png` (in a station folder), restart the game, and read the `logo:` lines in `radio.log`.
- **The game stays on a black screen while loading:** set `custom_text=0` in `radio.ini`.
- **No music:** make sure `music\` has supported files (the first line of `radio.log` says how many were found).
- **A song plays under your music:** with `game_sound=1`, check that the indexes match your game
  version. With `game_sound=0`, check that `silence_clone=1`.
- **The progress bar doesn't show:** check that `vise.ini` has `enable_overlay = true`. If it shows in the
  wrong place, move it with `bar_x` and `bar_y`.
- **YouTube doesn't play:** read the lines starting with `youtube:` in `radio.log`. Downloading the tools
  needs an internet connection the first time; if a song can't be found, yt-dlp may need an update
  (keep `youtube_auto_update=1`).
- **Spotify isn't picked up** (`radio.log` says `0x80070422`, or no media box appears in quick settings when
  Spotify plays): Windows' **Now Playing Session Manager** service (`NPSMSvc`) is disabled, often by a
  "debloat" tool. In an administrator Command Prompt run
  `reg add "HKLM\SYSTEM\CurrentControlSet\Services\NPSMSvc" /v Start /t REG_DWORD /d 3 /f`, and the same for
  the per-user copy named in `radio.log` (`NPSMSvc_` followed by letters and numbers), then restart the PC.
  `3` is Windows' normal setting (Manual).
- **Saves:** with the mod installed, a save made on Custom usually loads back onto Custom; if not, pick it on
  the wheel. Without the mod, the game most likely just picks a normal station for that car. To be safe,
  switch to a normal station before saving.

## Technical notes

- No game files are modified. The mod runs entirely in memory through VISE.
- The mod hooks the game's text, station and radio UI functions. Game-audio mode also replaces
  matching decoded radio audio and tracks nearby radio objects.
- The progress and volume bars are drawn through VISE's in-game overlay. VISE hands that overlay to the
  first plugin by file name that asks for it, which is this one; the mod passes it straight on, so other
  plugins that draw with it (for example `speedometer.asi`) and `.luau` scripts keep working.
  Without the overlay it falls back to its own click-through window on top of the game.
- Spotify is controlled through Windows' media controls. When the game runner doesn't allow those inside the
  game, the mod runs that part in a small helper (`rundll32` with the plugin file) that ends with the game.
- YouTube: yt-dlp finds each song's audio, ffmpeg decodes it, and the mod plays it like your own files.
  The tools are downloaded from their official releases, not shipped with the mod.
- Custom is a copy of a station in the mod's own memory. Game-audio mode keeps the copy's songs
  and replaces their output; the mod's own player can remove the songs instead.
- Built for GTA VI 1.0.2.1 only. If the game functions aren't where the mod expects, it turns those
  parts off and says so in `radio.log`.

---

## Building from source

The plugin is a VISE C++ plugin built with CMake and MSVC (Windows, x64). The GitHub Actions workflow in
`.github/workflows/build.yml` builds it on every push. When `VERSION` changes on `main`, it publishes a release (`v` + VERSION)
with the zip. A commit message containing `[republish]` replaces the release of the current version.

To build locally (Visual Studio 2022, CMake 3.24+):

```
git clone https://github.com/letilav0/VISE vise-sdk-src
cmake -S . -B build -A x64 -DVISE_ROOT=vise-sdk-src
cmake --build build --config Release
```

The plugin ends up in `build\modules\Release\gta6-custom-radio.asi`.

| Folder | Contents |
| :--- | :--- |
| `src/` | The plugin: music player, radio-wheel station, text and audio-data hooks, settings |
| `third_party/` | dr_mp3, dr_flac, dr_wav (David Reid) and stb_vorbis (Sean Barrett), public domain / MIT-0, as shipped with GTA6-FM |
| `package/` | The files that go into the release zip next to the built plugin |
| [`tools/`](tools/README.md) | Release data generators; not needed to build or install the plugin |

The original GTA6-FM is provided as-is for educational and personal use.
