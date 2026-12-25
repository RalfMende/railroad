# CS2-Icon-Mapping

Der folgende Befehl erzeugt `src/fmapping-cs2-icons.h` aus der aktuellen
`Mapping.xml` von LocDbConverterConsole. Er verwendet `FunctionTypeIndexCS2`
als Array-Index und `FunctionTypeZ21` als Wert. Nicht aufgeführte Indizes werden
bei der Verwendung auf `none` abgebildet.

Unter Debian/Ubuntu `xml2` und `curl` installieren und den Befehl im
`z21`-Verzeichnis ausführen:

```bash
sudo apt install xml2 curl
(
    set -euo pipefail
    tmp=$(mktemp -d src/.fmapping-XXXXXX)
    trap 'rm -f "$tmp/Mapping.xml" "$tmp/fmapping-cs2-icons.h"; rmdir "$tmp"' EXIT

    curl -fsSL https://raw.githubusercontent.com/RalfMende/LocDbConverterConsole/main/LocDbConverterConsole/Mapping.xml -o "$tmp/Mapping.xml"
    {
        printf '%s\n' '/* FunctionTypeIndexCS2 to FunctionTypeZ21; missing indices use none. */' \
                      'static const char *const cs2_icon_mapping[] = {' \
                      '    [0] = "none",'
        xml2 < "$tmp/Mapping.xml" |
            2csv mappings/mapping @FunctionTypeIndexCS2 @FunctionTypeZ21 |
            LC_ALL=C sort -t, -k1,1n |
            awk -F, '
                $1 == "" && $2 == "none" { next }
                NF != 2 || $1 !~ /^[1-9][0-9]*$/ ||
                $2 !~ /^[A-Za-z0-9_]+$/ || seen[$1]++ {
                    print "Invalid CS2 mapping: " $0 > "/dev/stderr"
                    exit 1
                }
                { printf "    [%s] = \"%s\",\n", $1, $2; count++ }
                END {
                    if (!count) {
                        print "No CS2 mappings found" > "/dev/stderr"
                        exit 1
                    }
                }
            '
        printf '%s\n' '};'
    } > "$tmp/fmapping-cs2-icons.h"
    mv "$tmp/fmapping-cs2-icons.h" src/fmapping-cs2-icons.h
)
```
