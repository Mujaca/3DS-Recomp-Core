# Netze fuer den Texturfilter "net"

Drei kleine Faltungsnetze zeichnen 2D-Texturen vierfach neu: `farbe` liest RGBA
und schreibt RGB, `schrift` liest und schreibt einen Kanal (Schrift-Atlanten),
`deckkraft` liest RGBA und schreibt die Deckkraft farbiger Texturen: bei
Beschriftungen mit weichem Schatten verraet nur die Farbe, was Buchstabe und was
Schatten ist. Trainiert wird nur auf Bildern, die
`train.py` selbst aus Systemschriften und Formen erzeugt; Spieldaten
kommen nicht vor. Braucht Python mit numpy, Pillow und torch, eine CPU genuegt.

    python tools/upscale/train.py farbe   farbe.npz   1300
    python tools/upscale/train.py schrift schrift.npz 1300
    python tools/upscale/train.py deckkraft deckkraft.npz 1300
    python tools/upscale/export.py farbe.npz schrift.npz deckkraft.npz

Ein vierter Wert nennt einen Stand, von dem aus weitergelernt wird. Die
mitgelieferten Gewichte entstanden in drei Runden (zusammen rund 45 Minuten je
Netz); `deckkraft` ging aus `schrift` hervor (Gewichte fuer die Farbe anfangs 0)
und lernte 19 Minuten. `export.py` schreibt `runtime/gpu/hw_upscale_net.h`; `hw_upscale.c`
rechnet damit im Compute-Shader, `tests/upscale_test.py` vergleicht das Ergebnis
mit einer Nachrechnung in numpy.
