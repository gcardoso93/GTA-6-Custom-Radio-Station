=================
GTA6 CUSTOM RADIO
=================

Your own radio station on GTA VI's radio wheel (PC, game version 1.0.2.1, VISE).

GTA6 Custom Radio adds a Custom station to the radio wheel. On it you can play your own music
(MP3, FLAC, WAV, OGG) while you drive. Custom is a separate station
with its own name, so the game's real stations aren't changed.

CREDITS
-------

This mod is a PC/VISE port of GTA6-FM by mastersword64, originally a PS5 mod:
https://github.com/mastersword64/GTA6-FM

It's built on his work: the idea, the radio-wheel approach and the music player design all come
from GTA6-FM. The audio decoders (dr_mp3, dr_flac,
dr_wav by David Reid, stb_vorbis by Sean Barrett) come with his project.
It runs on VISE by letilav0: https://github.com/letilav0/VISE

REQUIREMENTS
------------

- GTA VI 1.0.2.1 on a PC runner that VISE supports (Larp / CNF-Larp, LARPSLOP, VIctory,
  ReVIctory, Vesper)
- VISE installed: xinput1_4.dll, vise_core.dll and a plugins folder next to your runner .exe

INSTALL
-------

1. Copy the plugins folder from this zip into the folder that holds your runner .exe
   (for Larp that's Larp\bin\). It merges with the plugins folder that's already there.
   You should end up with:

   <runner folder>\plugins\gta6-custom-radio.asi
   <runner folder>\plugins\gta6-custom-radio\radio.ini
   <runner folder>\plugins\gta6-custom-radio\music\

2. Put your music in plugins\gta6-custom-radio\music\. Sub-folders are fine.
3. Start the game, get in a car, open the radio wheel and pick the new station.

Updating: replace gta6-custom-radio.asi only. Keep your own radio.ini;
settings added in newer versions are appended to your radio.ini automatically.

Coming from the earlier test version (gta6-fm.asi): delete plugins\gta6-fm.asi. The first
time the game starts, your plugins\gta6-fm folder (settings and music) is moved to
plugins\gta6-custom-radio automatically. The mod stays off while the old gta6-fm.asi is still there.

Uninstalling: delete plugins\gta6-custom-radio.asi and the plugins\gta6-custom-radio folder. The mod doesn't change
any game files or saves; everything happens in memory while the game runs.

HOW TO USE
----------

- Pick Custom on the radio wheel in any car to hear your music. Pick another station to switch back.
- Custom pauses when you pause the game, get out of the car, turn the car radio off or switch away from the game window,
  and resumes where it left off.
- After you load a save, your car goes back to Custom if that was your last choice.
- The music only plays while you're in a vehicle.

Controls (defaults)
~~~~~~~~~~~~~~~~~~~

  Action                                                    Controller             Keyboard
  -------------------------------------------------------   --------------------   --------
  Next song                                                 RB + A                 End
  Previous song (restarts the song if more than 3 s in)     RB + B                 Home
  Pause / play                                              RB + X                 Pause
  Volume up / down                                          (not set)              ] / [
  Custom on / off without the wheel                         (not set)              F8

The song and pause buttons only work while Custom is playing, so they don't get in the way of the
game's own controls. With live_radio=1 none of these controls are used, like on the game's stations.

Your music
~~~~~~~~~~

Custom plays the music files in plugins\gta6-custom-radio\music\ (MP3, FLAC, WAV, OGG).
Sub-folders are scanned too. Restart the game after adding music, because the folder is read at startup.

Song names come from the files' own tags (ID3 in MP3, Vorbis comments in FLAC and OGG, INFO or ID3
in WAV) and show as "Artist - Title". A file without tags shows its file name instead. The song
playing on Custom is shown on the radio wheel under the station name, on the wheel's own title and
artist lines like the game's stations (see song_lines), and written to radio.log.

SETTINGS (PLUGINS\GTA6-CUSTOM-RADIO\RADIO.INI)
------------------------------------

Settings are read when the game starts, so restart the game after editing. Lines starting
with ; are comments.

General
~~~~~~~

  mode   (default: wheel)
      wheel: Custom is a station on the radio wheel. hotkey: no wheel entry, switch Custom
      on/off with the toggle key/button. radio_off: Custom plays whenever the radio wheel is
      set to OFF.

  station_name   (default: Custom)
      The name shown on the radio wheel.

  station_icon   (default: 0)
      Logo on the wheel. 0 = default, 1-22 = use the logo of that wheel station (copied,
      that station keeps its own). The numbers follow the game's internal station order, so
      try a few.

  volume   (default: 35)
      Starting volume, 0-100.

  shuffle   (default: 1)
      1 = play Local Music in random order (each song once before any repeats), 0 = folder
      order.

  pause_when_unfocused   (default: 1)
      1 = pause when you switch away from the game window.

  respect_turn_off   (default: 1)
      1 = Custom stops when you turn the car radio off with the wheel's Turn Off button, and
      plays again when you turn it on.

  live_radio   (default: 0)
      1 = live radio, like the game's stations: Custom keeps playing while you're not
      listening, so you tune back in mid-song (or a few songs later), and the first song starts
      somewhere in the middle. The song, pause, volume and shuffle controls are off. Time in
      the pause menu doesn't count, and breaks under 10 seconds (a glance at the
      radio wheel) just resume.

  mute_game_radio   (default: 1)
      1 = turn the car's own radio volume down while Custom plays. Not needed in wheel mode,
      since Custom has no songs of its own; set 0 if a car's radio ever stays quieter than
      usual.

  silence_clone   (default: 1)
      1 = Custom has no game songs of its own, so only your music plays. Leave on.

  song_lines   (default: 1)
      1 = show the song title and artist on the radio wheel's own song lines (the smaller
      text under the station name), like the game's stations. Needs custom_text=1.

  show_song   (default: 1)
      1 = also put the song in Custom's name on the wheel, as wheel_text says.
      Needs custom_text=1.

  wheel_text   (default: "{station}")
      Custom's name on the wheel while a song plays. {station} = station_name, {title} and
      {artist} come from the file's tags, {song} = Artist - Title, ~n~ starts a new line.
      With song_lines=0, try "{station} | {song}" or "{station}~n~{title}~n~{artist}".

  song_max_chars   (default: 40)
      Longest title, artist or song on the wheel, in characters; longer names end in "...".
      0 = no limit.

  custom_text   (default: 1)
      1 = Custom has its own name. 0 = safe mode: Custom shows a hidden station's name
      instead (use only if the game has trouble loading).

Keyboard
~~~~~~~~

Values: F1-F12, PGUP, PGDN, HOME, END, INSERT, DELETE, PAUSE, NUMPLUS, NUMMINUS,
a letter or digit, [ ] - = ,, or a key code like 0x77. Leave empty to turn a key off.

  Setting          Default   Action
  --------------   -------   ------
  key_next_track   END       Next song
  key_prev_track   HOME      Previous song
  key_pause        PAUSE     Pause / play
  key_vol_up       ]         Volume up
  key_vol_down     [         Volume down
  key_shuffle      (empty)   Shuffle on / off
  key_toggle       F8        Custom on / off (mainly for hotkey mode)
  key_probe        F7        Diagnostics: write radio-wheel details to radio.log

Controller (Xbox / XInput)
~~~~~~~~~~~~~~~~~~~~~~~~~~

Values: buttons joined with +: RB LB A B X Y UP DOWN LEFT RIGHT BACK START LS RS
(for example RB+A or LB+UP). Leave empty to turn a button combo off.

  Setting          Default   Action
  --------------   -------   ------
  pad_next_track   RB+A      Next song
  pad_prev_track   RB+B      Previous song
  pad_pause        RB+X      Pause / play
  pad_vol_up       (empty)   Volume up
  pad_vol_down     (empty)   Volume down
  pad_shuffle      (empty)   Shuffle on / off
  pad_toggle       (empty)   Custom on / off (mainly for hotkey mode)
  pad_probe        RB+BACK   Diagnostics: write radio-wheel details to radio.log

FILES THE MOD WRITES
--------------------

- plugins\gta6-custom-radio\radio.log: what the mod did this session (also mirrored into VISE's vise.log).
  Include it when reporting a problem.
- plugins\gta6-custom-radio\state.ini: remembers whether your last station was Custom.
  Safe to delete.

TROUBLESHOOTING
---------------

- Custom isn't on the wheel: get out of the car and back in. Check radio.log for lines starting with wheel:.
- The game stays on a black screen while loading: set custom_text=0 in radio.ini.
- No music: make sure music\ has supported files (the first line of radio.log says how many were found).
- A song plays under your music: check that silence_clone=1.
- Saves: with the mod installed, a save made on Custom loads back onto Custom. Without the mod, the game
  most likely just picks a normal station for that car. To be safe, switch to a normal station before saving.

TECHNICAL NOTES
---------------

- No game files are modified. The mod runs entirely in memory through VISE.
- It hooks four game functions: the text lookup, the audio data lookup, and the two functions the radio wheel
  asks for a station's song and artist text. They only answer for Custom and hand every other request straight
  back to the game.
- Custom is a copy of a station in the mod's own memory, with its songs removed. The game's real stations
  aren't modified.
- Built for GTA VI 1.0.2.1 only. If the game functions aren't where the mod expects, it turns those
  parts off and says so in radio.log.
