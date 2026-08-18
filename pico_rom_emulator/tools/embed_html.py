#!/usr/bin/env python3
"""Convert index.html to a gzipped C byte array for embedding in Pico firmware."""
import gzip
import sys
import os

def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    html_path = os.path.join(script_dir, '..', 'web', 'index.html')
    out_path = os.path.join(script_dir, '..', 'src', 'web_ui_data.h')

    with open(html_path, 'rb') as f:
        raw = f.read()

    compressed = gzip.compress(raw, compresslevel=9)

    with open(out_path, 'w') as f:
        f.write('// Auto-generated from web/index.html - DO NOT EDIT\n')
        f.write('#ifndef WEB_UI_DATA_H\n')
        f.write('#define WEB_UI_DATA_H\n\n')
        f.write('#include <stdint.h>\n\n')
        f.write(f'#define WEB_UI_SIZE {len(compressed)}\n')
        f.write(f'// Original size: {len(raw)} bytes, compressed: {len(compressed)} bytes\n\n')
        f.write('static const uint8_t web_ui_data[] = {\n')

        for i, byte in enumerate(compressed):
            if i % 16 == 0:
                f.write('    ')
            f.write(f'0x{byte:02x}')
            if i < len(compressed) - 1:
                f.write(', ')
            if i % 16 == 15:
                f.write('\n')

        f.write('\n};\n\n')
        f.write('#endif // WEB_UI_DATA_H\n')

    print(f'Embedded {len(raw)} bytes -> {len(compressed)} bytes gzipped ({len(compressed)*100//len(raw)}%)')

if __name__ == '__main__':
    main()
