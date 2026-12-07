#!/usr/bin/env python3
"""Convert the declared web tar artifact to a deterministic C++ asset table."""
import json
import mimetypes
import sys
import tarfile

# Note:.agents/notes/implemented/process/2026-11-26-adr-003-frontend-build-and-packaging.md
with tarfile.open(sys.argv[1]) as archive, open(sys.argv[2], 'w') as out:
    out.write('#include "src/server/static_assets.h"\nnamespace illuminator::server {\nconst std::vector<Asset>& embedded_assets() { static const std::vector<Asset> assets={\n')
    for member in sorted(archive.getmembers(), key=lambda m: m.name):
        if not member.isfile():
            continue
        name = member.name
        if name.startswith('./'):
            name = name[2:]
        if name.startswith('dist/'):
            name = name[5:]
        data = archive.extractfile(member).read()
        literal = ''.join('\\x%02x' % b for b in data)
        mime = mimetypes.guess_type(name)[0] or 'application/octet-stream'
        out.write('{%s,std::string("%s",%d),%s},\n' % (json.dumps('/'+name),literal,len(data),json.dumps(mime)))
    out.write('};return assets;}\n}\n')
