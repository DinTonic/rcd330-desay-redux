import os,re,collections,subprocess
def load(p):
    d={}
    for l in open(p):
        f=l.rstrip('\n').split('\t')
        if len(f)>=3:d[f[1]]=f[2]
    return d
R=load('/s/radio.symvers');B=load('/s/built.symvers')
src='/k/src'; exp={}
rx=re.compile(r'EXPORT_(?:UNUSED_)?SYMBOL(?:_GPL(?:_FUTURE)?)?\(\s*([A-Za-z0-9_]+)\s*\)')
for r,ds,fs in os.walk(src):
    if '/.git' in r or r.startswith(src+'/Documentation') or r.startswith(src+'/tools'):continue
    if r.startswith(src+'/arch/') and not r.startswith(src+'/arch/arm'):continue
    for f in fs:
        if f.endswith(('.c','.h','.S')):
            p=os.path.join(r,f)
            try:t=open(p).read()
            except:continue
            for s in rx.findall(t): exp.setdefault(s,[]).append(os.path.relpath(p,src))
mk={}
def cfgof(path):
    d,f=os.path.split(path);x=f.rsplit('.',1)[0]+'.o';out=set()
    while True:
        m=os.path.join(src,d,'Makefile')
        if m not in mk:
            try:mk[m]=open(m).read().replace('\\\n',' ')
            except:mk[m]=''
        for g in re.finditer(r'^[^#\n]*?(?:obj|[a-z0-9_-]+)-\$\(CONFIG_([A-Za-z0-9_]+)\)\s*[:+]?=\s*([^\n]*)',mk[m],re.M):
            if x in g.group(2).split(): out.add(g.group(1))
        if out or not d:break
        x=os.path.basename(d)+'/'; d=os.path.dirname(d)
        if len(d.split('/'))<1:break
        return out
    return out
def rank(names):
    c=collections.Counter();nofile=0
    for s in names:
        fs=exp.get(s)
        if not fs:nofile+=1;continue
        for cc in set().union(*[cfgof(f) for f in fs[:2]]) or {'(always/'+os.path.dirname(fs[0])+')'}:c[cc]+=1
    return c,nofile
bo=[s for s in B if s not in R]; ro=[s for s in R if s not in B and R[s]=='vmlinux']
c,n=rank(bo);print('BUILT-ONLY -> disable candidates',n,c.most_common(70))
c,n=rank(ro);print('RADIO-ONLY -> enable candidates; no-source-export',n,c.most_common(50))
print('radio-only absent from this source:',sorted(s for s in ro if s not in exp)[:90])
