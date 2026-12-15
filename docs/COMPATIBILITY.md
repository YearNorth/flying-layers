# FlyingLayers · compatibilità / compatibility

Versione / version 1.0.4 · 15 dicembre 2026

OBS di riferimento / reference OBS: **31.1 o successivo / or later (compilato contro / built against 31.1.1)**.

Livelli di prova / test levels: **provato su hardware** (macchina vera, prodotto usato in OBS) · **provato in emulazione** (macchina virtuale o emulazione) · **verifica statica** (pacchetto controllato senza avviarlo) · **non provato**. / **tried on hardware** (real machine, product used in OBS) · **tried in emulation** (virtual machine or emulation) · **static check** (package checked without running it) · **not tried**.

## Sistemi / Systems

| Sistema / System | Pacchetto / Package | Prova / Tested | Note / Notes |
| --- | --- | --- | --- |
| macOS Apple Silicon, OBS 31.1+ | `flying-layers-1.0.4-macos-universal.pkg` / `.tar.xz` | **provato su hardware** / **tried on hardware** | Test automatici su libobs con OpenGL e Metal a ogni versione; usato in OBS sul Mac di sviluppo, anche come transizione del TAKE di EasyMatrix e TimeManager; 1.0.1: un elemento ritagliato con il filtro Stile di SimpleTools provato in volo; 1.0.2: motion blur con il T-bar tirato indietro verificato dai test automatici; 1.0.3: wipe, dissolvenze con il motion blur e bordi come in OBS verificati dai test automatici; 1.0.4: nessuno sfarfallio con le curve che rimbalzano, verificato dai test automatici e da una scansione di tutti gli effetti con tutte le curve. / Automated libobs tests with OpenGL and Metal at every version; used in OBS on the development Mac, also as the TAKE transition of EasyMatrix and TimeManager; 1.0.1: a cropped element with SimpleTools's Style filter tried in flight; 1.0.2: motion blur with the T-bar pulled back checked by the automated tests; 1.0.3: wipes, fades with motion blur and edges as in OBS checked by the automated tests; 1.0.4: no flicker with overshooting curves, checked by the automated tests and by a scan of every effect with every curve. |
| macOS Intel, OBS 31.1+ | stesso pacchetto universale / same universal package | **non provato** / **not tried** | Il pacchetto contiene la parte Intel; nessun Mac Intel per provarla. / The package has the Intel slice; no Intel Mac to try it. |
| Windows 10/11 x64, OBS 31.1+ x64 | `flying-layers-1.0.4-windows-x64.zip` | **provato su hardware** / **tried on hardware** | Provato dall'autore su un PC Windows x64 con OBS 33.0.1, nessun problema (dicembre 2026); le modifiche dalla 1.0.1 alla 1.0.4 non ancora provate su un PC Windows, solo con i test automatici nella macchina virtuale (riga sotto). / Tried by the author on a Windows x64 PC with OBS 33.0.1, no problems (December 2026); the 1.0.1 to 1.0.4 changes not yet tried on a Windows PC, only with the automated tests in the virtual machine (row below). |
| Windows 11 ARM con OBS x64 / with OBS x64 | `flying-layers-1.0.4-windows-x64.zip` | **provato in emulazione** / **tried in emulation** | Test automatici Direct3D 11 in una macchina virtuale Windows 11 (Parallels su Mac Apple Silicon): con il pacchetto 1.0.4, 116 controlli superati, compresi dissolvenze, wipe, zoom, scorrimenti e voli con le curve che rimbalzano (15 dicembre 2026). / Automated Direct3D 11 tests in a Windows 11 virtual machine (Parallels on an Apple Silicon Mac): with the 1.0.4 package, 116 checks passed, fades, wipes, zooms, slides and flights with overshooting curves included (15 December 2026). |
| Windows ARM64 nativo / native, Linux | — | — | Nessun pacchetto. / No package. |

## Limiti / Limits

- Con un OBS diverso da quello di riferimento il plugin può non caricarsi: ABI e versione di Qt possono cambiare. / With an OBS other than the reference one the plugin may not load: ABI and Qt version can change.
- Firma: Mac ad hoc, non notarizzato; Windows senza Authenticode. / Signature: Mac ad hoc, not notarized; Windows without Authenticode.

## Test automatici / Automated tests

`dev/scripts/dev-test-macos.sh` (macOS, OpenGL e Metal) e `dev/scripts/build-tests-windows.sh` (Windows). Costo misurato: 24 layer a 1080p in circa 4-6 ms per fotogramma. / Measured cost: 24 layers at 1080p in about 4-6 ms per frame.

Un problema su un sistema non provato? Scrivi a info@yearnorth.com con il log di OBS. / A problem on a system not tried? Write to info@yearnorth.com with the OBS log.
