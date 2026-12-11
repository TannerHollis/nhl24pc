# How online play works

NHL 24 normally plays online through EA's servers. Our port sends the game to a private server instead, which
signs players in and matches them. The server is a separate project and its code is private. Some comments here
call it "the stand-in".

The setting is off until you turn it on under **Settings > Network**. While it's off, the port doesn't contact
any server.

## What leaves your PC

| What | When | How it's sent |
|---|---|---|
| Your username, password, invite code or recovery code | When you type them on the account page | Encrypted |
| Your PC's name | When you sign in | Encrypted |
| The port's online version | With every account request | Encrypted |
| Your final score and match details | After an online match | Encrypted |
| The game's own online traffic, including matches | While you're online | **Not encrypted** |

The server can also see your internet address, as any server can.

## How your account is kept safe

- **Your password is never saved** on your PC.
- **"Remember me" saves a sign-in token**, encrypted so that only your Windows account can read it. On Linux
  nothing is saved, so you sign in each time.
- **The server is remembered.** The first time you connect, the port saves the server's security certificate.
  If a different one appears later, the port shows a warning and sends nothing. It can't check the very first
  connection.
- **Logs hide sign-in tokens.** Crash dumps don't, so never share them.

## If you stream or share your screen

The full network statistics show internet addresses: the server's, and another player's if the game connects
straight to them. The ping web shows only names and delays. Choose **Compact: ping web only**
on the Network tab, or turn the statistics off. Keep the Network tab itself off screen too, because it shows
the server's address.

## Reading the score

The game doesn't send the final score of an online match, so the port reads it from the game's memory when the
match ends and reports it to the server. It does this only in its own process. If the game's code isn't the
version it expects, it doesn't read the score. See `src/core/port_score_report.cpp`.
