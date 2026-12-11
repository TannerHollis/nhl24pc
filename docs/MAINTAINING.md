# Maintaining this fork

## Version numbers

There are two, and they change for different reasons.

| | Where | Changes when |
|---|---|---|
| **Version** | `NHLPORT_VERSION` in `src/common/port_version.h` | We release a new build |
| **Online version** | `OnlineVersion` in `src/core/libraries/np/port_account.cpp` | Older games can no longer play online with the new one |

### Version

Change `NHLPORT_VERSION`, and nothing else. These all read it:

- the game window's title, the logs and the properties of `nhl24.exe`
- the launcher, which shows the version of the `nhl24.exe` next to it
- the Linux package and AppImage names, here and in GitHub's builds

A release is three numbers, with an optional small letter for a quick fix: `0.10.0` or `0.10.0a`. A build for
playtesters adds `-playtest` and a count: `0.10.0-playtest.1`, then `0.10.0-playtest.2`, up to the release.

- **First number**: a big change for players
- **Second number**: new features, or fixes brought in from HajDEO
- **Third number**: our own fixes

Tag releases `online-v0.10.0`. HajDEO's tags look like `v0.9.5`, and both sets live in the same checkout.

The port doesn't look for updates. Neither the game nor the launcher contacts GitHub, so neither can replace
itself with HajDEO's build.

### Online version

The server turns away games whose online version is too old. Raising it makes every player update, so leave it
alone unless it's needed.

## Making the downloads

A release has two files. After a build:

```powershell
powershell -ExecutionPolicy Bypass -File tools\make_release.ps1
```

makes the Windows zip in `build\`. On Linux, `docs/linux/make-linux-appimage.sh build/nhl24` makes the AppImage.

Don't add a settings file to `user\` in the zip. Players unzip updates over their old folder, so it would replace
their settings. Put it in `defaults\` instead.

## Bringing in fixes from HajDEO

| Remote | Repository | Use |
|---|---|---|
| `origin` | `HajDEO/nhl24pc` | Read only. Never push here. |
| `private` | `TannerHollis/nhl24pc` | Ours. Push `online-play` here. |

Block pushes to `origin` once on each PC:

```powershell
git remote set-url --push origin DISABLED
```

Then, with everything committed and nobody testing:

1. Get HajDEO's latest work and see what's new. If nothing is listed, we're up to date.

   ```powershell
   git fetch origin
   git log --oneline online-play..origin/main
   ```

2. Merge it into `online-play`.

   ```powershell
   git merge origin/main
   ```

   Expect conflicts in `src/common/port_version.h`, where we keep our version, and in `README.md`, where we
   keep ours.
3. In `port_version.h`, set `NHLPORT_UPSTREAM_VERSION` and `NHLPORT_UPSTREAM_COMMIT` to what you merged, and
   raise our version.
4. Build, run the unit tests, then play a match offline and one online.
5. Push to `private` only.

To take one fix from an open pull request, use its number:

```powershell
git fetch origin pull/47/head
git cherry-pick -x FETCH_HEAD
```

This takes the last commit only. `-x` records where it came from. Pull requests that HajDEO hasn't merged
haven't been reviewed by HajDEO, so read and test them first.

We're currently based on HajDEO's v0.9.5, commit `54946a56`.
