# Grafikausgabe mit Vulkan

Der Hardware-Renderer (`runtime/gpu/hw_d3d11.c`, `hw_present.c`,
`hw_upscale.c`) zeichnet wahlweise mit Direct3D 11 oder Vulkan. Es gibt ihn
nur einmal: Zwischenspeicher, Ruecklesen, Schichten, Zwischenbilder und
Texturfilter sind derselbe Code. `runtime/gpu/vk_d3d.c` stellt den Teil der
D3D11-Schnittstelle, den er benutzt, noch einmal bereit und fuehrt ihn mit
Vulkan aus.

Auswahl: Optionsmenue, Anzeige, "Grafikausgabe" (gilt ab dem naechsten Start),
`port.ini` `[display] renderer = d3d11|vulkan` oder `--renderer vulkan`. Ohne
brauchbares Vulkan springt D3D11 ein. Standard unter Windows ist D3D11.

## Voraussetzungen und Regeln

* Vulkan 1.3 mit `VK_KHR_push_descriptor`; `vulkan-1.dll` wird erst bei Bedarf
  geladen, zum Bauen reichen die Header in `third_party/vulkan`.
* Nur Funktionen, die auch MoltenVK (Mac) kennt. **Keine Geometry-Shader**: der
  Vertex-Shader `VSFilt` liest die drei Ecken seines Dreiecks selbst.
* Kein D24S8 (AMD, Apple): D32_SFLOAT_S8. `HLE_VKNO24=1` erzwingt das zum Testen.

## Shader

Der HLSL-Quelltext steht nur einmal in den drei Dateien. D3D11 uebersetzt ihn
zur Laufzeit; fuer Vulkan liegt er uebersetzt in `runtime/gpu/vk_spirv.h`. Nach
jeder Aenderung an einem Shader (dxc mit SPIR-V-Ausgabe aus dem Vulkan SDK):

```
python tools/vk_shaders.py --dxc <Vulkan SDK>/Bin/dxc.exe
```

`python tools/vk_shaders.py --check` (Teil von `tools/check.py`) meldet eine
veraltete Datei. Die zugeschnittenen Pixelshader sind dort *ein* Shader mit
47 Specialization Constants (`spec_key`).

## Aufbau von vk_d3d.c

* Jede Uebergabe an die Grafikkarte hat eine Nummer (Timeline-Semaphore). Was
  sie benutzt, wird erst danach wiederverwendet oder freigegeben.
* Dynamische Puffer: `WRITE_DISCARD` nimmt eine Scheibe, die die Karte nicht
  mehr liest. Staging-Texturen sind Puffer im Hauptspeicher.
* Pipelines entstehen in eigenen Threads. Bis eine fertig ist, zeichnet der
  allgemeine Shader (`vkd_ready`); beim ersten Start fehlen Texturfilter
  deshalb kurz. Cache: `shadercache/vk-pipelines.bin`.
* `HLE_VKLOG=1` listet jede Pipeline mit ihrer Bauzeit, `HLE_VKVALID=1`
  schaltet die Pruefschicht des SDK ein (`VK_LAYER_PATH=<SDK>/Bin`).

## Gleichheit der Bilder

`python tests/hw_test.py --vulkan` laesst denselben Selbsttest wie D3D11
laufen. Das native Bild, also alles, was das Spiel selbst sieht, ist gleich.
In interner Aufloesung sind die Bilder ohne Filter ebenfalls gleich; mit
Texturfilter und Kantenglaettung weichen einzelne Kantenpixel ab (die
Uebersetzer runden verschieden).

## Offen: Linux und Mac

* `vk_d3d.c` benutzt noch `d3d11.h` und Win32 (Sperren, Threads, Fenster). Fuer
  andere Systeme: eigener kleiner Header mit denselben Namen, Flaeche ueber SDL.
* Der Rest der Plattform (Fenster, Ton, Eingabe, Seitenschutz) ebenso.
* Mac: ARM64 (SSE in `gpu.c`), Speicherseiten von 16 KB, MoltenVK noch nicht
  getestet.
