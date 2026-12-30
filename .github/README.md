# xdg-desktop-portal-wlr, with my patches

This is [xdg-desktop-portal-wlr](https://github.com/emersion/xdg-desktop-portal-wlr), the screen sharing portal for
wlroots compositors, with fixes I needed on [my sway](https://github.com/nikarh/sway). Everything about the portal itself
is in [its README](../README.md) and its man page. Please don't report problems with this fork there.

It's based on the latest xdg-desktop-portal-wlr **release**, now 0.9.0.

| Change | In short |
|---|---|
| [Windows are remembered](#windows-are-remembered) | Chromium asks once when you share a window, not twice |
| [A closed window doesn't crash it](#a-closed-window-doesnt-crash-it) | the picker comes back instead |
| [Shares go on while the picker is open](#shares-go-on-while-the-picker-is-open) | a second share doesn't freeze the first |
| [Smaller fixes](#smaller-fixes) | leaks, one bad consumer ending every share, `max_fps` |

On Arch it's `xdg-desktop-portal-wlr-nikarh-git` in [my pacman repository](https://github.com/nikarh/arch-repo).

## Windows are remembered

**Why:** Chromium shows a preview in its own dialog. When you press Share, it closes the session of the preview and opens
a new one with the preview's restore token. The portal could only restore screens, so for a window the picker came up a
second time.

A window is now remembered by its identifier (`ext-foreign-toplevel-list`), as a screen is by its name. A token can
only point at a window that still exists: if it's gone, the picker comes back. It needs a persist mode, for example:

```
# ~/.config/systemd/user/xdg-desktop-portal-wlr.service.d/persist.conf
[Service]
Environment=XDPW_PERSIST_MODE=transient
```

`transient` keeps a choice while the app that got it runs, never across restarts, and that now holds for restored
sessions too: a transient choice can't come back as a permanent one because the app asks for that.

## A closed window doesn't crash it

**Why:** if the window you picked closed while the picker was open, the portal passed the dead window to the compositor,
which disconnected it (`create_source: invalid arguments`). systemd started it again, but the share was lost.

Now the choice is checked once the picker answers. A window that closed, or a screen that was unplugged, brings the picker
back. A window that closes between the choice and the start of the share ends that share cleanly.

With `chooser_type=dmenu`, a window is recognised by the identifier at the end of its line, not by the whole line: a
title that changes while the picker is open doesn't make the portal take the window for a closed one.

## Shares go on while the picker is open

**Why:** the portal did nothing else while a picker was open. A screen you were sharing in a call froze for as long as
another app's picker was on the screen.

Running shares now get their frames while the picker is open. Other portal requests still wait for it.

## Smaller fixes

- One PipeWire consumer that can't take any of the offered formats no longer makes the portal exit, which ended every
  other share as well. It still exits when the connection to PipeWire breaks, so that systemd restarts it.
  ([#385](https://github.com/emersion/xdg-desktop-portal-wlr/issues/385))
- With `max_fps`, a capture that was put off is cancelled with its frame. It used to start later anyway, with no buffer
  or with the next frame's. ([#384](https://github.com/emersion/xdg-desktop-portal-wlr/issues/384),
  [#407](https://github.com/emersion/xdg-desktop-portal-wlr/pull/407))
- Leaks, one of each per share: the capture source, and the request of `CreateSession`, which also couldn't be closed.
  ([#90](https://github.com/emersion/xdg-desktop-portal-wlr/issues/90))

The Screenshot portal is unchanged: it runs grim on the whole screen without asking, for any caller. I have it off:
`org.freedesktop.impl.portal.Screenshot=none` in `~/.config/xdg-desktop-portal/sway-portals.conf`.
