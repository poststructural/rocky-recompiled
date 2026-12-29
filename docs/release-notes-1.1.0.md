Rocky Recompiled 1.1.0: an unofficial native PC version of Rocky (original
Xbox, 2002), made by static recompilation. It contains none of the game's
data: you need your own copy of Rocky for the original Xbox (USA).

**New**

- Works with [RecompLauncher](https://recomplauncher.com): pick your copy once,
  change the settings there, back up your saves, and Play goes straight into
  the game. In Big Picture mode it starts in fullscreen.
- Two controllers: the second one is player 2, also when it is connected in the
  middle of a game.
- The game's messages talk about your PC instead of the Xbox hard disk, and PC
  OPTIONS has Quit to Desktop.

**Fixed**

- A crash at start-up on graphics cards with little memory of their own, such
  as Intel UHD. The game asked for over 4 GB of graphics memory; at 1080p it now
  needs under 1 GB for the same buffers.
- When the game cannot start its graphics it now says why, instead of closing
  without a word.
- Lines missing from log.txt.

**Already playing through RecompLauncher?** The game now keeps its saves in the
launcher's own folder. To carry on with an old save, copy the `UserData` and
`TitleData` folders from `%LOCALAPPDATA%\RockyRecompiled` into the game's
`recompdata` folder. Without RecompLauncher nothing moves.

**Needs** Windows 10 or 11 (64-bit) and a GPU with Vulkan 1.3 drivers.

Thank you to sp00nznet (xboxrecomp), gamboozino (ngbrecomp, whose later fixes
to its USB and graphics code are part of this release) and the xemu developers:
the game runs on their work. Thank you too to everyone who sent a bug report.

Not affiliated with or endorsed by Rage Games, Ubi Soft, MGM or United
Artists. "Rocky" © United Artists Corporation.
