import re, sys

import os
p = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    os.path.dirname(os.path.abspath(__file__)), '..', 'web', 'index.html')
h = open(p, encoding='utf-8').read()
ids = set(re.findall(r'id=["\']([^"\']+)["\']', h))
used = set(re.findall(r'getElementById\(["\']([^"\']+)["\']\)', h))
used |= set(re.findall(r'\$\(["\']([A-Za-z0-9_]+)["\']\)', h))
missing = sorted(i for i in used if i not in ids)
print('ids:', len(ids), 'used:', len(used), 'missing:', missing)
print('has tab:', '还原原厂分区' in h,
      '| facRestoreAll:', 'facRestoreAll' in h,
      '| facRestoreOne:', 'facRestoreOne' in h,
      '| /factory-restore:', '/factory-restore' in h,
      '| /factory-parts:', '/factory-parts' in h,
      '| /upload:', '/upload' in h)
print('size:', len(h.encode('utf-8')))
# crude brace balance check on <script> block(s)
scripts = re.findall(r'<script[^>]*>(.*?)</script>', h, re.S)
for i, s in enumerate(scripts):
    print('script', i, 'len', len(s), 'braces', s.count('{'), s.count('}'), 'parens', s.count('('), s.count(')'))
