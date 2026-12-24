lazyusf
=======

Converter for Ultra 64 Sound Format (usf and miniusf) by Josh W (http://joshw.info) based on 64th Note.

This tool is based on JoshW's audacious plugin "lazyusf". It was rewritten to a standalone commandline tool.

Later adapted by fd to work on macOS/arm64 and have an interactive interface.

## Build
```bash
mkdir -p build
cd build
cmake ..
make
```
#### Build Dependencies
* cmake
* make
* gcc
* gcc-c++
* [optional] flac-devel: needed if you wish to write directly to .flac files
* [optional] SDL2: needed if you want support for on-the-fly playback (macOS: `brew install sdl2`; Linux: `SDL2-devel` on RPM systems or `libsdl2-dev` on DEB systems)

## Usage
```bash
lazyusf [OPTIONS] "soundtrack name.miniusf"
```
By default the file is played back. Pass `--export-file` (`-x`) to write the PCM output to "soundtrack name.miniusf.au" instead. For more help run lazyusf without any parameters.

### Muting samples
While a track plays, lazyusf lists the instrument samples it has heard so far, numbered in the order they first played, 20 to a page. The number row `1`-`0` and the letter row `q`-`p` mute the samples on the current page, `Shift` + the same key solos them (when anything is soloed, only soloed samples are heard), and `[` / `]` switch pages. Muting a sample un-solos it and vice versa. A lit cell is a sample playing right now; red is muted, green soloed, grey silenced by another sample's solo. Shift + the number row assumes a US layout (`!@#$%^&*()`).

`c` switches the keys between muting samples and muting the song's 16 MIDI channels (`1`-`0`, `q`-`y`). Channels come from libultra's sequence player, so they are only available once lazyusf has traced a playing note back to its channel; until then, and for games with their own sound driver, the keys stay on samples. Both kinds keep their own mutes and solos, and a note is only heard if its sample and its channel are both audible. `--mute-channels 2-16` mutes channels from the start, e.g. for exports.

`v` toggles a table of the current page's samples (or of the channels, with the samples each has played): ROM start offset, size, loop points, the note range and base note from the game's sound bank (libultra banks only), and how many notes have played on each.

Other keys: `space` pause, `n` next track, `b` back, `f` toggle forever (on by default when playing), `x` exit.

`--mute 1,3,5-7` mutes samples from the start, which also works with `--export-file`. Muting works by watching the emulated hardware: lazyusf tracks which RAM buffers hold which sample as the game copies them from the ROM, hands the audio processor silence when it reads a silenced sample, and restarts that voice's ADPCM decoder from a zero state. It is grouped by sample, not by sequence channel.



## FAQ
Q: The output of Donkey Kong 64 is slower than in the original game.

A: The USF Set for DK64 was ripped from the PAL version, see [kode54's comment](http://hcs64.com/mboard/forumlong.php?showthread=40219). Lazyusf only takes care of emulating NTSC Roms, hence timings get wrong and DK64 internally samples at 21617 Hz. To fix that, simply enable rounding the samplerate by using the -r option.

## TODO
