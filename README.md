# asciirc

A terminal Rocket.Chat client in the style of irssi. It takes around **6MB of memory** and runs easily
on devices like a Pi Zero `:)`

![asciirc](screenshot.gif)

## Install

On macOS with Homebrew:

```
brew install tamasgal/tap/asciirc
```

## Build

To build from source you need a C99 compiler and OpenSSL.

```
make
```

## Configure

The config file is `~/.config/asciirc/config`. Run `chmod 600` on it, otherwise it will complain `;)`

Log in with a personal access token (My Account, Personal Access Tokens in Rocket.Chat) or with a
username, in which case asciirc asks for the password at startup.

One server:

```
server = https://chat.example.com
user_id = YOUR_USER_ID
token = YOUR_TOKEN

theme = solarized-dark
nicks = name
```

Several servers, each in its own `[name]` section, with the shared settings at the top:

```
theme = solarized-dark
nicks = name
highlight = Tamas, deploy

[work]
server = https://chat.example.com
user_id = YOUR_USER_ID
token = YOUR_TOKEN
highlight = oncall, release

[home]
server = https://chat.example.org
username = YOUR_USERNAME

[lab]
server = https://chat.lab.example
user_id = YOUR_USER_ID
token = YOUR_TOKEN
insecure = 1
```

Options:

- `server`, `user_id`, `token`, `username`: where and how to log in
- `insecure = 1`: do not verify the TLS certificate of that server
- `theme`: `default`, `solarized-dark`, `solarized-light`, `monokai`, `gruvbox`, `gruvbox-light`, `nord`, `dracula`, `tokyo-night`, `catppuccin-mocha`, `catppuccin-latte`, `one-dark`, `everforest`, `rose-pine`, `kanagawa`, `ayu-dark`, `ayu-light`, `github-dark`, `github-light`, `nightfox`, `palenight`, `zenburn`, `papercolor-light`, `synthwave`, `matrix`, `amber`, `mono`, or `random` for a different one at every start
- `nicks = name` shows real names, `nicks = username` shows usernames
- `downloads`: where attachments are saved, default `~/Downloads`
- `images`: `auto` (default), `iterm`, `kitty` or `off`, how images are shown in the terminal
- `previews`: maximum height in rows of the inline image previews below messages, default 8, `0` turns them off
- `logs`: where the local history is kept, default `$XDG_DATA_HOME/asciirc/logs` or `~/.local/share/asciirc/logs`, `off` turns it off
- `backfill = on`: also download the full history of every room, see below
- `backfill_limit = joined|all`: download the history back to the time you joined each room (default), or all of it
- `backfill_delay`: seconds between two requests of the full history download, default 10
- `sidebar = on`: show the window list on the left at startup, `sidebar_width` sets its width in columns (default 20)
- `notify = off`: no desktop notification for mentions and highlights. They are sent as `OSC 9`, which iTerm2, kitty, WezTerm and Ghostty show as notifications (in tmux only with `set -g allow-passthrough on`)
- `highlight`: comma separated keywords that highlight a message like a mention. Case does not matter and only whole words match. At the top they apply to all servers, in a `[name]` section only to that server, in addition to the global ones. Your username always highlights. Can be given several times

`./asciirc -S work` connects to the `[work]` server only.

## Run

```
./asciirc
```

Type `/help` inside the client for commands. `./asciirc -h` lists the command line options.

`make install` copies the binary to `/usr/local/bin`, `make PREFIX=~/.local install` to somewhere else.

## Usage

Windows:

- `Ctrl+G` go to a window: type a number or part of a name (`work/gen` for a server), `Tab` cycles matches, `Enter` switches
- `Ctrl+X` or `Alt+A` jump to the next window with unread messages
- The `[Act: ...]` list in the status bar shows windows with activity: mentions, direct messages and highlight keywords first in the highlight colour, then windows with new messages in bold, then windows with only joins and other events dimmed. The number in brackets counts unread messages
- When you switch to a window with unread messages, a `-- new messages ---` line marks where you left off
- `Ctrl+N` / `Ctrl+P` next / previous window
- `Ctrl+B` or `Alt+B` (or `/sidebar`) shows or hides the sidebar on the left, a list of all windows with their numbers and unread counts, grouped by server when there are several. The current window is highlighted, rooms with unread messages, mentions or direct messages are shown in the same colours as in the `[Act: ...]` list. It is hidden while the terminal is too narrow, `/sidebar 30` sets the width
- `Ctrl+H` moves the focus to the sidebar (showing it until you leave, if it is off): `j` / `k` move, `Ctrl+U` / `Ctrl+D` half page, `g` / `G` top / bottom, `Enter` opens the window and goes back to the messages, `Space` opens it and stays in the sidebar, `f` marks the room as a favourite or removes the mark (the Rocket.Chat favourite, shared with the web client), `Tab` / `Shift+Tab` cycle the type shown (all, channels, direct messages, group messages, favourites), `/` filters by name as you type (`Enter` keeps the filter, `Esc` clears it), `Ctrl+L`, `Esc` or `q` go back to the messages. Favourites are listed at the top and shown with every type. The type stays selected after leaving, the name filter does not. If your terminal sends `Ctrl+H` for Backspace (`stty erase ^H`), Backspace keeps working and `Ctrl+H` is not available
- `PgUp` / `PgDn` or `Ctrl+U` / `Ctrl+D` scroll half a page, `Ctrl+K` / `Ctrl+J` one line. While scrolled up, `Enter` jumps back to the bottom and keeps what you typed
- `Ctrl+S` scroll mode: `j` / `k` line, `Ctrl+U` / `Ctrl+D` half page, `Ctrl+B` / `Ctrl+F` page, `g` / `G` top / bottom, `/` searches older lines as you type (`Enter` keeps the match, `Esc` cancels), `n` / `N` next older / newer match, `q` or `Esc` leaves and jumps back to the bottom

Messages:

- `Ctrl+R` select a message, `Up` / `Down` move the selection
- `r` or `Enter` reply in its thread, `Esc` cancels the reply
- `+` react: type an emoji name, `Tab` cycles matches, `Enter` sends, the same emoji again removes it
- `Tab` completes @mentions, and the argument of `/join` (channels), `/part`, `/close`, `/window` (open windows), `/query`, `/whois` (users) and `/msg` (users, or open channels after `#`)
- `Ctrl+C` clears the input
- `Ctrl+O` (or `Ctrl+M` in terminals with the kitty keyboard protocol) opens the input in `$EDITOR` (default `vi`) to write a longer message. Save and quit to put it into the input, `Enter` sends it. Quitting without saving keeps the input as it was
- Pasted text with several lines stays in the input (newlines show as `^J`) and is sent as one message

Files:

- `/upload file... [description]` uploads files to the current room, or to the thread of a selected reply. `Tab` completes paths
- Dropping a file on the terminal (Terminal.app, iTerm2, Ghostty, kitty and others that support bracketed paste) asks `Upload file to #room? y/n`. If the input already starts with `/upload`, the dropped path is inserted instead, so a description can follow
- Attachments show as `[file] name (size, type)`. In terminals with image support, image attachments get an inline preview below the message (the server's thumbnail when it has one), downloaded in the background one at a time while they are on screen. Select the message with `Ctrl+R` and press `o`: images are shown in the terminal (iTerm2 and WezTerm via the iTerm2 image protocol, kitty and Ghostty via the kitty graphics protocol, other formats than PNG are converted with `sips` on macOS there). In the image view `n` / `p` switch between the attachments of the message, `d` saves, `o` opens it in the system viewer, `q` closes. Other files, or images in terminals without graphics (Terminal.app, tmux), are saved to the downloads directory and opened with `open` / `xdg-open`. The client downloads with its own credentials, so no browser session is needed

Local history:

- Every message of every room is appended to `<logs>/<server>/<room>.jsonl` (`<user> (<Name>).jsonl` for direct messages), one Rocket.Chat message object per line. An edited message (or one with new reactions or replies) is appended again with the same `_id`, the last line wins
- Attachments are downloaded to `<logs>/<server>/files/<id>/<name>` in the background, one at a time, and opening or previewing them uses the local copy
- After a restart or a lost connection (sleep, network change), the messages that were missed are fetched page by page until the gap is closed, also for rooms that have no open window. Opening a window shows its history from disk right away
- The history goes back to the first start, plus the last 100 messages of each room. With `backfill = on` (or `/backfill on`) the rest of the history is downloaded too, back to the time you joined each room (`backfill_limit = all` goes back to the first message), one page of 100 messages per server every `backfill_delay` seconds (most active rooms first), so it can take hours on a big server but barely loads it. It continues where it stopped after a restart, older messages go to `<logs>/<server>/old/<room>.jsonl`
- The status bar shows the progress on the right: `[sync 3/12]` while missed messages are fetched, `[files 5]` while attachments are downloaded, `[history 42%]` while the full history is downloaded (`paused` while offline). `/backfill` shows per server what is running right now (room, page, how long it has been waiting for the server) and which rooms are still incomplete. A request the server does not answer within 60s is given up, so nothing hangs until the next reconnect
- Scrolling to the top of a window loads older messages, from disk first and then from the server
- When a server cannot be reached at startup, its windows and history are shown from disk and the client connects in the background, like after a lost connection. With a password login the password is kept in memory until then
- Edits and deletions of old messages made while the client was not running are not picked up

Commands: `/join #channel`, `/create [-p] #channel [user...]`, `/query user`, `/part`, `/names`, `/whois user`, `/win list`, `/server`, `/stats [server]`, `/theme name|random`, `/upload file`, `/backfill [on|off]`, `/sidebar [on|off|width]`, `/quit`.

## License

MIT, see `LICENSE`.
