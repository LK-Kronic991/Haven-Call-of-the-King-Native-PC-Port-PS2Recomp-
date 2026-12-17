# Building from source

You need Windows, [MSYS2](https://www.msys2.org) (UCRT64) with `gcc`, `cmake`, `ninja` and `python`, and your own US disc image. Run everything from this folder in a UCRT64 shell.

`tools/PS2Recomp` is [PS2Recomp](https://github.com/ran-j/PS2Recomp) at commit `ccc1655f4fe015b1615eb1a5d63e15acf6d69561` with all of this project's changes in it. `tools/apply_runtime_patches.py` holds the same changes as a script; it needs the original files from git, so to change or re-run it, clone that commit into `tools/PS2Recomp` first.

Some files are made from the disc and are not here:

| File | Made with |
|---|---|
| `extracted/` | all files of your disc image |
| `work/unpacked/game.elf` | `python tools/unrnc.py haven extracted/SLUS_205.17 work/unpacked` |
| `tools/haven_nusound2_rec.inl` | `python tools/irx_recomp.py extracted/SYS250/NUSOUND2.IRX 1a0000 tools/haven_nusound2_rec.inl nus2` |
| `tools/haven_vu1_terrain_gen.inl` | `HAVEN_GAME_ELF=work/unpacked/game.elf python tools/vucap/terrain_gen.py` |
| `work/dll/haven_dll_table.h`, `recomp_output/` | `recompile.sh` |

Then:

1. `build_ps2recomp.sh` builds the recompiler.
2. `recompile.sh` turns the game's code into C++.
3. `build_game.sh` builds `game/Haven.exe`.
4. `python launcher/make_release.py` packs the launcher and downloads into `launcher/out/release`.

`launcher/haven_setup.py` does the same steps on a player's PC and is the best place to see how they fit together.
