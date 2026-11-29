import os,re,collections
def load(p):
    d={}
    for l in open(p):
        f=l.rstrip('\n').split('\t')
        if len(f)>=3:d[f[1]]=int(f[0],16)
    return d
R=load('/s/radio.symvers');B=load('/k/out/Module.symvers')
good={k for k in R if k in B and R[k]==B[k]}; bad={k for k in R if k in B and R[k]!=B[k]}
ref=re.compile(r'\b([stue]#[A-Za-z0-9_]+)')
rec={};seen=set()
for r,_,fs in os.walk('/k/out'):
  for f in fs:
    if not f.endswith('.symtypes'):continue
    defs={};ex=[]
    for l in open(os.path.join(r,f)):
        l=l.rstrip('\n')
        if not l:continue
        n,_,b=l.partition(' ')
        if re.match(r'^[stue]#',n):defs[n]=b
        else:ex.append((n,b))
    for n,b in ex:
        if n in seen or (n not in good and n not in bad):continue
        seen.add(n);v={};st=ref.findall(b)
        while st:
            x=st.pop()
            if x in v:continue
            d=defs.get(x,'')
            v[x]=d;st.extend(ref.findall(d))
        rec[n]=(b,frozenset((k,d) for k,d in v.items()),os.path.join(r,f)[8:])
proved=set()
for n in good&set(rec):proved|=rec[n][1]
rows=[]
for n in bad&set(rec):
    u=[x for x in rec[n][1] if x not in proved and 'UNKNOWN' not in x[1]]
    rows.append((len(u),n,u))
rows.sort(key=lambda r:(r[0],r[1]))
h=collections.Counter(min(r[0],50) for r in rows);print('bad symbols by unproven-type count',sorted(h.items())[:16],'...50+:',h[50])
g=collections.defaultdict(list);D={}
for k,n,u in rows:
    if k<=25:
        key=tuple(sorted(t for t,_ in u));g[key].append(n)
        for t,d in u:D[t]=d
print('match',len(good),'differ',len(bad))
for key,ns in sorted(g.items(),key=lambda kv:(len(kv[0]),-len(kv[1])))[:14]:
    print(len(ns),'symbols e.g.',ns[:3],'unproven:',key[:10])
c=collections.Counter()
for key,ns in g.items():
    for t in key:c[t]+=len(ns)
print('most blamed',c.most_common(25))
for t,_ in c.most_common(10):print(' DEF',t,D[t][:600])
