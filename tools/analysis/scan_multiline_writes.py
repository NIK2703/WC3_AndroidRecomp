import re, json
from pathlib import Path
regs='eax|ecx|edx|ebx|esi|edi|ebp'
pat=re.compile(r'c->(?:'+regs+r')[ \t]*\n[ \t]*(?:=|\+=|-=|\*=|/=|%=|&=|\|=|\^=|<<=|>>=|\+\+|--)')
hits=[]; total=0
for line in Path('build/tmp_gpr_all/inputs.txt').read_text().splitlines():
    p=Path(line.strip())
    if not p.exists(): continue
    t=p.read_text(encoding='utf-8',errors='replace')
    for m in pat.finditer(t):
        total+=1
        if len(hits)<10:
            ln=t.count('\n',0,m.start())+1
            hits.append((str(p),ln,t[m.start():m.start()+40].replace('\n','\\n')))
print(json.dumps({'total':total,'examples':hits},indent=1))
