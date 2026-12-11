# NHL24 PC, with online play

**NHL 24 for the PlayStation 4, running on your PC, with online matches between players.**

This is a fork of [HajDEO's NHL24 PC port](https://github.com/HajDEO/nhl24pc), which runs the PS4 version of
NHL 24 using a modified [shadPS4](https://github.com/shadps4-emu/shadPS4). HajDEO made the port. We added
online play, player accounts and in-game settings.

Our part is built with help from AI (Claude).

Online play is a small, invite-only playtest. To join it or get help, come to the
[Discord](https://discord.gg/6hXCbkj7n).

> **This is the game side only.** The online server is a separate, private project. You can build this and play
> offline, but you can't run online play from this repository alone. See [Contributing](#contributing).

> **You need your own copy of NHL 24 for PS4.** There are no game files here, and we can't help you find
> them.

## What we added

- **Online matches** against other players (see [what works](#what-works)).
- **Player accounts**: a username and password, created in the game with an invite code.
- **In-game settings**: press **Home** for picture, sound, account and network settings.
- **Network statistics**: an optional on-screen display of the connection during matches.
- **Stability work**: fixes for graphics memory problems that could crash the game.

Everything else, including the launcher and the Linux version, comes from HajDEO's port and shadPS4.

## What works

| | Windows | Linux |
|---|---|---|
| Playing offline | Works | Works in HajDEO's version. We haven't tested ours. |
| Online Versus, 1 on 1 | Full matches work in playtests | Untested |
| NHL Threes Online, 1 on 1 | Full matches work in playtests | Untested |
| World of Chel and Hockey Ultimate Team | Don't work | Don't work |

**Known limits**

- In Threes, the second player can't choose a team yet. They get Chicago, or Carolina if the first player
  chose Chicago.
- Rarely, the game closes by itself a few seconds after it starts. Start it again.
- The graphics driver can still crash or freeze the game ("device lost"), sometimes in the middle of a match.
- The first minutes stutter while the game prepares its graphics. This gets better as you play.
- On Linux, final scores aren't reported to the server, and you sign in each time you play.

## Install

**Windows**

1. Download the Windows zip from [Releases](https://github.com/TannerHollis/nhl24pc/releases) and unzip it. Pick
   any folder except Program Files.
2. Open `launcher.exe` and choose **Install from PKG…**. Pick your own NHL 24 game file (`.pkg`), then do the same
   with its 1.60 update file.
3. Press **Play**.

**Linux**

1. Download the AppImage from [Releases](https://github.com/TannerHollis/nhl24pc/releases) and allow it to run as a
   program.
2. Open it and install your own NHL 24 game file (`.pkg`) and its 1.60 update file.
3. Press **Play**.

**If Windows says it protected your PC**, choose **More info**, then **Run anyway**. Our files aren't signed, so
Windows doesn't recognise them yet.

**Starting takes about 20 seconds** behind a loading screen. The first start after an update can take 1 to 3
minutes while it prepares the graphics again. If the game closes by itself in the first few seconds, start it
again.

**Already have HajDEO's version?** On Windows, unzip ours over your old folder. Your game, saves and settings
are kept.

You need Windows 10 or 11, or Linux (64-bit), a graphics card with Vulkan 1.3 (NVIDIA GTX 10 series or newer, or
AMD RDNA), 8 GB of memory and about 40 GB of free space.

## Play online

You need the server's address and an invite code, which come with a playtest invite.

1. In the game, press **Home** and open the **Network** tab.
2. Type the server's address and press **Enter**. It shows "Saved."
3. Tick **Play online** and press **Restart the game now**.
4. When the game starts again, choose **Create account**. Enter your invite code, a username (3 to 16 letters,
   digits, `-` or `_`) and a password (8 or more characters). Save the recovery code it gives you.

[First time: get online](docs/ONLINE_PLAY.md#first-time-get-online) has the details.

To play a match, choose the same mode as the other player and search at about the same time.

**Before you join**

- This is a private test server. It isn't EA's, and it doesn't connect to EA's servers.
- Use a password you don't use anywhere else. It's sent encrypted, but match traffic isn't, so don't type
  anything private in the game.
- The server records match traffic so we can fix bugs.
- Please don't post the server's address in public. If you stream, check
  [what to keep off screen](docs/ONLINE_PLAY.md#if-you-stream-or-share-your-screen).
- The first time you go online, the game copies your saves to `user/saves-before-online`, just in case.

The online server's code is private and isn't part of this repository. [How online play works](docs/ONLINE_PLAY.md)
explains what the port sends to it.

## Report a bug

Tell us about online problems on [Discord](https://discord.gg/6hXCbkj7n). For anything else, open an issue on
this page. Say what you were doing, when it happened, and which version you have. The version is in the game
window's title.

**Never share crash dumps.** These are the `.dmp` and `.mem` files in `user\log`. They're copies of the game's
memory and can contain what someone needs to get into your account.

We may ask for `user\log\shad_log.txt`. It can show your account name, the server's address and folder names
from your PC, so send it privately rather than posting it. Never post `account.json`.

## Build

You only need this to change the port. The [maintainer guide](docs/MAINTAINING.md) covers version numbers
and bringing in fixes from HajDEO, and [developer tools](docs/DEVELOPER_TOOLS.md) covers testing.

**Windows**: install [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)
with C++, [LLVM](https://github.com/llvm/llvm-project/releases), [CMake](https://cmake.org/) 3.24 or newer and
[Ninja](https://ninja-build.org/). Then run:

```powershell
git clone --recursive https://github.com/TannerHollis/nhl24pc.git
cd nhl24pc
powershell -ExecutionPolicy Bypass -File tools\build_nhlport.ps1
powershell -ExecutionPolicy Bypass -File launcher\build_launcher.ps1
```

This makes `nhl24.exe` and `launcher.exe` in `build\`.

**Linux**: see the [Linux build guide](documents/building-linux.md).

| Folder | What's in it |
|---|---|
| `src/` | The port. Changes for NHL 24 are marked `nhlport`. |
| `launcher/` | The Windows launcher |
| `docs/linux/` | The Linux launcher, packaging scripts and guide |
| `game_patches/` | Small fixes applied to the game while it runs |
| `tools/` | Scripts for building, measuring and finding bugs |
| `docs/` | Our guides, and HajDEO's development diary in Slovak |
| `documents/` | Guides from shadPS4 |
| `release/` | The default settings and controls that packages start with |

## Contributing

Anyone can help with the game side, with issues and pull requests here. You don't need special access. Some
online changes also need the server, which is private. [CONTRIBUTING.md](CONTRIBUTING.md) explains which is
which, and how to ask for server access.

## Credits

- **[HajDEO](https://github.com/HajDEO)** made NHL24 PC. You can support their work on
  [Ko-fi](https://ko-fi.com/hajdeo).
- **The [shadPS4](https://github.com/shadps4-emu/shadPS4) team** made the emulator it's built on.
- **[hooman-zamboni](https://github.com/hooman-zamboni)**, **[lilrags16](https://github.com/lilrags16)**,
  **[0ktav1us](https://github.com/0ktav1us)** and others contributed to HajDEO's port. Their work is listed in
  [HajDEO's release notes](https://github.com/HajDEO/nhl24pc/releases).

## License

GPL-2.0-or-later, the same as HajDEO's port and shadPS4. See [LICENSE](LICENSE) and [LICENSES](LICENSES).

This project isn't affiliated with EA, the NHL or Sony. NHL and EA SPORTS are trademarks of their owners.
