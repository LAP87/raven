# tinkerglass side of the try-out route

Used by `python -m raven_analog.tryout` (guide: [docs/TRY-ON-TINKERGLASS.md](../docs/TRY-ON-TINKERGLASS.md)).

| File | What |
|---|---|
| `UPSTREAM` | the tinkerglass repository and the commit the patch applies to |
| `core.patch` | our changes to tinkerglass core: `tg_ui_present_video` / `tg_ui_key_or_fd` for the viewer, and the display lease blending DJI's GUI with global alpha 0 so VIDEO0 shows under it |
| `twotoz_analog/` | the mod shell: menu entries, channel list, VIDEO0 viewer, on-goggle Sparrow2 loader, stock recovery |

`tryout get` clones upstream tinkerglass at `UPSTREAM`, applies `core.patch`. `tryout sync` copies
`twotoz_analog/` into `mods/twotoz_analog`, adds the receiver from this repository (`device/`,
`s2/`, `third_party/opendji/sdr/fm_cvbs_demod.h`) and builds the Sparrow2 hook into its `assets/`.

To move to a newer tinkerglass: check out the new commit, apply `core.patch` (fix it where it no
longer applies), test on the goggles, then write the new commit into `UPSTREAM` and regenerate the
patch with `git diff --binary <commit> -- device host > core.patch`.

Applied, this is a modified version of tinkerglass (AGPL-3.0-or-later); see `../NOTICE`.
