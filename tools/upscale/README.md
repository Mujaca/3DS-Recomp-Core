# Netze fuer den Texturfilter "net"

Zwei kleine Faltungsnetze zeichnen 2D-Texturen vierfach neu: `farbe` liest RGBA
und schreibt RGB, `schrift` liest und schreibt einen Kanal (Schrift-Atlanten und
die Deckkraft aller anderen Texturen). Trainiert wird nur auf Bildern, die
`train.py` selbst aus Systemschriften und Formen erzeugt; Spieldaten
kommen nicht vor. Braucht Python mit numpy, Pillow und torch, eine CPU genuegt.

    python tools/upscale/train.py farbe   farbe.npz   1300
    python tools/upscale/train.py schrift schrift.npz 1300
    python tools/upscale/export.py farbe.npz schrift.npz

Ein vierter Wert nennt einen Stand, von dem aus weitergelernt wird. Die
mitgelieferten Gewichte entstanden in drei Runden (zusammen rund 45 Minuten je
Netz). `export.py` schreibt `runtime/gpu/hw_upscale_net.h`; `hw_upscale.c`
rechnet damit im Compute-Shader, `tests/upscale_test.py` vergleicht das Ergebnis
mit einer Nachrechnung in numpy.
