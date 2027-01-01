#!/usr/bin/env python3
"""moc's output -> a header with only its qt_pluginMetaData array (the plugin's binary JSON
metadata), for guest/src/qportux.cpp. The rest of moc's output is for the Qt it came with."""
import re, sys
src = open(sys.argv[1]).read()
m = re.search(r'qt_pluginMetaData\[\]\s*=\s*\{(.*?)\};', src, re.S)
if not m:
    sys.exit('no qt_pluginMetaData in ' + sys.argv[1])
body = m.group(1)
if "'Q', 'T', 'M', 'E', 'T', 'A'" not in body and "'Q','T','M','E','T','A'" not in body:
    sys.exit('qt_pluginMetaData does not start with QTMETADATA')
if "'q', 'b', 'j', 's'" not in body and "'q','b','j','s'" not in body:
    sys.exit('qt_pluginMetaData is not binary JSON (qbjs), which Qt 5.6 reads')
open(sys.argv[2], 'w').write('static const unsigned char qt_pluginMetaData[] = {' + body + '};\n')
