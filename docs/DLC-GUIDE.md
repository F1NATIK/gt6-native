# Using your GT6 DLC

GT6's DLC (the car packs, paint chips and racing suit) is already in the game. Your own purchase unlocks it.
To use it in the PC version, you need the files that prove your purchase. They come from your own PS3,
or from RPCS3 if you have already set up your DLC there. The PC version does not include any of them.

## What you need

| What | What it is | Where it comes from |
|---|---|---|
| DLC files (`vou26.edat`, `vou35.edat` ...) | One small file per pack, saying what it unlocks | Your PS3: `dev_hdd0/game/BCES01893/USRDIR/vou/`. In RPCS3, the same path inside its `dev_hdd0` folder. |
| Licences (`EP9001-BCES01893_00-....rap`) | Your purchase licence, one per pack | Made from the `.rif` files and `act.dat` in your PS3's `dev_hdd0/home/<user>/exdata/`, plus that console's ID. RPCS3's wiki explains how. Keep the file names exactly as they are: the name is how the licence is found. |
| Key file (`ps3_keys.txt`) | The PS3 system keys needed to read the files | You provide this yourself, from the PS3 homebrew tools you already use. The PC version does not include these keys, and we don't link to them. |

## Where to put them

**If you already use RPCS3** with your DLC installed and working, there's nothing to copy. On the launcher's
Files page, set "RPCS3 dev_hdd0" to your RPCS3 `dev_hdd0` folder, then put `ps3_keys.txt` next to `GT6.exe`
(in the same folder as `gt6-launcher.ini`).

**If you have your DLC as a .pkg file** (from your own PS3), install it from the launcher's **Game updates** page, the same way as game updates. Its DLC files go into the right folder for you, and files already in the game's folder are kept. You still need your licences and key file, as below.

**Without RPCS3**, copy the files into the PC version's save data folder (`run\dev_hdd0` by default):
- DLC files: `run\dev_hdd0\game\BCES01893\USRDIR\vou\`
- licences: `run\dev_hdd0\home\00000001\exdata\`
- and `ps3_keys.txt` next to `GT6.exe`

**Already-decrypted DLC files** need no licence and no key file. Put them in
`run\dev_hdd0\game\BCES01893\USRDIR\vou\`. A file there is used in place of the RPCS3 copy with the same name.

## The key file

A plain text file, one key per line, in the form `NAME = hex`. Lines starting with `#` are ignored.
Which names you need depends on your DLC files. The launcher lists any that are missing.

    EDAT_KEY_0 = ...
    EDAT_KEY_1 = ...
    RAP_KEY    = ...
    RAP_PBOX   = ...
    RAP_E1     = ...
    RAP_E2     = ...
    SDAT_KEY   = ...        (only for SDATA files)
    PKG_KEY    = ...        (only for installing .pkg files on the Game updates page)
    NP_OMAC_KEY_2 = ...     (only for licence-free DLC files)

## If DLC doesn't show up

The launcher's Files page lists each DLC file and what is missing for it. `gt6.log` also gets one line
per locked pack, saying why (for example `licence ....rap not found`, or `fails its hash check`, which
means the licence or the key file doesn't match the DLC file).
