# PS3 keys for the PC version

The PC version reads your own PS3 files: the game updates, Sony's firmware file (PS3UPDAT.PUP) and any DLC.
Those files are locked with PS3 system keys. The PC version and its launcher do not include any keys.

## The easy way

On the launcher's **Game files** page, **Install** tab:

- **If RPCS3 is on your PC**, the launcher finds it and makes `ps3_keys.txt` from it by itself.
- **If RPCS3 isn't on your PC**, press **Get the keys**. The launcher downloads RPCS3 from its official GitHub
  releases (about 36 MB), takes the keys, then deletes the download. Nothing is installed.
- **If RPCS3 is somewhere unusual**, press **Choose rpcs3.exe**.

## Making ps3_keys.txt yourself

Put a text file called `ps3_keys.txt` in your game files folder. Write one key per line as `NAME = hex digits`.
Lines starting with `#` are notes. These are the same keys PS3 tools and RPCS3 use.
The launcher's **Which keys are needed?** button shows this list and ticks the keys your file already has.

| Name | Hex digits | What it's for |
|---|---|---|
| `PKG_KEY` | 32 | Opens Sony's game update and DLC pkgs |
| `SCEPKG_ERK` | 64 | Opens the system packages inside PS3UPDAT.PUP |
| `SCEPKG_RIV` | 32 | Goes with SCEPKG_ERK |
| `SELF_APP_ERK_1C` | 64 | Decrypts the firmware modules the game needs (libsre, libfiber) |
| `SELF_APP_RIV_1C` | 32 | Goes with SELF_APP_ERK_1C |
| `SELF_NPDRM_ERK_1C` | 64 | Decrypts the game program from update 1.22 (EMAIN.SELF) |
| `SELF_NPDRM_RIV_1C` | 32 | Goes with SELF_NPDRM_ERK_1C |
| `NP_KLIC_KEY` | 32 | Unlocks the game program's licence |
| `NP_KLIC_FREE` | 32 | The licence key for free content, used with NP_KLIC_KEY |
| `EDAT_KEY_1` | 32 | Reads the DLC files (`vou*.edat`) |
| `RAP_KEY` | 32 | Turns a `.rap` licence into the key for a paid DLC pack |
| `RAP_PBOX` | 32 | Goes with RAP_KEY |
| `RAP_E1` | 32 | Goes with RAP_KEY |
| `RAP_E2` | 32 | Goes with RAP_KEY |

Only some DLC needs these:

| Name | Hex digits | What it's for |
|---|---|---|
| `EDAT_KEY_0` | 32 | Reads older-format DLC files |
| `SDAT_KEY` | 32 | Reads free (SDAT) DLC files |
| `NP_OMAC_KEY_2` | 32 | Checks some DLC licence types |

The first nine are needed to install and play. The DLC keys only matter if you use DLC; the four RAP keys only
for paid DLC with `.rap` licences. Keep `ps3_keys.txt` to yourself: don't share or upload it.
