# Altair Recomp

*Assassin's Creed* (2007) as a native app for Macs with Apple silicon.

**A fork of [scimitar-recomp](https://github.com/T01iK/scimitar-recomp) by Anatoliy Shulika, and it
would not exist without it.**

## Features

- **Play in 5K at 60 frames per second.** Razor-sharp at 5120x2880, and smooth even in the crowded market
  of Damascus. (Tested on a 14-inch MacBook Pro with M2 Pro.)
- **Plug in your controller and play.** The game uses the Mac's own controller support, over
  Bluetooth or USB, and picks up your controller as soon as you touch it. Tested with a DualShock 4
  (PlayStation 4); DualSense (PlayStation 5), Xbox and other controllers that macOS supports
  are read in the same way and should work too. No vibration yet.
- **Sound as its makers intended.** In the days of Windows XP, it took a sound card like Creative's to hear
  this game's environmental audio (EAX): the echo of a stone corridor, the open air of a city. Later
  versions of Windows lost it. Here it is back, rebuilt to stay close to the original hardware, and on
  by default.

## Where it comes from

scimitar-recomp brought *Assassin's Creed II* and *Brotherhood* back to the Mac by translating the
games' own code into code for Apple silicon, and it built the translator, the Windows layer and the
launcher used here. This fork takes one game further: the first one. Large parts of what makes it
playable are the work of [xeij](https://github.com/xeij), who offered them to scimitar-recomp as pull
requests. If you want to play AC2 or Brotherhood, go there.

> **Beta.** The game saves, runs smoothly and has been stable from the start into Damascus,
> but we have not played it to the end. See [what works](#what-works).

> Not affiliated with, endorsed by or connected to Ubisoft. *Assassin's Creed* is a trademark
> of Ubisoft Entertainment. **There are no game files here, and no ready-made app**: you build
> the app on your own Mac, from the copy of the game you bought.

## Play it in five steps

You need a Mac with an M1 chip or newer, macOS 15 or newer, a Steam account and about 15 GB of
free space while installing (7 GB afterwards). It takes an hour at most, mostly waiting.

The commands below go in **Terminal** (in Applications → Utilities). Copy one block at a time,
paste it, and press Return.

### 1. Buy the game

[Assassin's Creed: Director's Cut Edition on Steam](https://store.steampowered.com/app/15100).
Steam says it is for Windows only. That is fine, but it also means that Steam on a Mac will not
download it; step 3 does.

### 2. Install the tools

Apple's developer tools (a window asks for confirmation; "already installed" is fine too):

```bash
xcode-select --install
```

[Homebrew](https://brew.sh), if you do not have it: follow the one line on its website. Then
[DepotDownloader](https://github.com/SteamRE/DepotDownloader), which downloads games you own from
Steam:

```bash
brew tap steamre/tools && brew install depotdownloader
```

### 3. Download the game

About 7 GB, with English voices. The command shows a QR code: scan it with the Steam app on your
phone to sign in.

```bash
depotdownloader -app 15100 -depot 15101 15102 15103 15104 15105 -manifest 6069281283132590476 7552942014800488543 955570183091429394 1339565258141488428 6565765873954649091 -qr -validate -dir "$HOME/Library/Application Support/Altair Recomp/game"
```

If it stops halfway, run it again: it goes on where it was.

### 4. Build and install the app

```bash
git clone https://github.com/jaalten/altair-recomp.git ~/altair-recomp
```

```bash
~/altair-recomp/install.sh
```

This translates the game's code, compiles it for your Mac, tries the result for a moment and puts
**Assassin's Creed** in your Applications folder. It took 6 minutes on an M2 Pro; other Macs may need
longer. You will hear the fans.

### 5. Play

Open **Assassin's Creed** from Applications. A launcher shows the settings first; press Play.
Choose your screen's resolution in the game itself, under its graphics options.

A controller works when it is connected through Bluetooth or USB, before or during the game.
If you use a mouse and keyboard, the game's own controls menu lists the keys.

## Updating

```bash
git -C ~/altair-recomp pull && ~/altair-recomp/install.sh
```

The app is replaced only once the new one is built and has been tried. Your saves and settings
stay.

## Where everything is

| | |
|---|---|
| The app | `/Applications/Assassin's Creed.app` |
| The game's files | `~/Library/Application Support/Altair Recomp/game` |
| Your saves | `~/Library/Application Support/Altair Recomp/saves` |
| The app before the last update | `~/Library/Application Support/Altair Recomp/previous version` (add `.app` to its name to use it) |
| Messages of the last session | `~/Library/Logs/Altair Recomp.log` |
| Building leftovers, safe to delete | `~/Library/Caches/altair-recomp` |

Playing needs only the first three; Homebrew and the download of this project can go. To remove
the game, delete all of the above. **Keep a copy of your saves.**

## What works

Played by hand on a MacBook Pro with M2 Pro, macOS 15, up to 5120x2880:

- The start in the Abstergo lab, the Animus tutorial, the first memory, the open world after it, and
  Damascus with its crowded market in the second memory block.
- A session of an hour and 40 minutes without a crash.
- Saves, video, sound, full screen, keyboard and mouse, DualShock 4.
- 60 frames per second at 5120x2880 in the village where it used to drop below 30, one of the heavier early places,
  and no noticeable drop in the market of Damascus.

**Not tried yet:** Acre and Jerusalem, the rest of the story, other Macs, other controllers. If you get there, please [say how it went](https://github.com/jaalten/altair-recomp/issues),
and attach the log.

**Known problems:** a rare short stutter, and bodies that sometimes stretch after a kill or a hit.

**Not a bug:** people in the Animus menus and some early scenes have no faces. The original does
that too.

## What this fork adds to scimitar-recomp

`main` gets one tested improvement per commit, so
[its history](https://github.com/jaalten/altair-recomp/commits/main) is the full list. In short:

- **Speed:** from below 30 to 60 frames per second in the places measured
  ([how](docs/AC1_PERFORMANCE.md)). The game is held at 60, because above that its physics
  misbehaves, on Windows too.
- **5K:** the highest resolutions no longer crash.
- **Sound:** no more stutter or coarse voices, and the EAX reverb and muffling that the game had on
  Creative sound cards of its time.
- **Controllers:** they are found when they are not the first one connected, and used as soon as
  you touch them.
- **Comfort:** straight to the title screen, full screen, and a frame-rate display. Each is a
  switch in the launcher.
- **By xeij:** progress that is saved, memory that is given back, the 60 frames per second cap,
  missing Direct3D features and more.

## For developers

- `./install.sh --test` makes a separate **Assassin's Creed (test)** app with its own settings and a
  copy of your saves, next to the installed game. `./install.sh --help` has the other settings.
- [docs/AC1_WINDOWS.md](docs/AC1_WINDOWS.md) explains how the port works,
  [docs/AC1_PERFORMANCE.md](docs/AC1_PERFORMANCE.md) how it became fast, and
  [docs/SCIMITAR_RECOMP.md](docs/SCIMITAR_RECOMP.md) is the original project's README, with the
  translator, the tests and the other games. Their code is still here, which keeps it easy to
  exchange improvements, but this fork does not look after it.
- `games/ac1/profile.proftext` tells the compiler how often each function runs, so that it can
  optimize the busy ones. It holds function labels and counts, nothing from the game itself.
- New work happens on a branch and reaches `main` as one commit, when it is finished and tested.
  Everything here may be taken back into scimitar-recomp.

This is a collaboration between a person and AI: Jona chooses the direction, plays the game and
judges the results, and [Claude](https://claude.com/claude-code) writes most of the code. The
original project was made the same way.

## License

[GPL-2.0-or-later](LICENSE), like scimitar-recomp.
