import re,subprocess,itertools,multiprocessing,os,shutil,sys
R={}
for l in open('/s/radio.symvers'):
    f=l.split('\t');R[f[1]]=int(f[0],16)
os.chdir('/k/out')
SRC=sys.argv[1]; d,b=os.path.split(SRC)
c=open('%s/.%s.o.cmd'%(d,b)).readline().split(':=',1)[1].strip()
c=re.sub(r'-Wp,-MD,\S+','',c);c=re.sub(r'\s-c\s+-o\s+\S+',' ',c).replace(' -g ',' ')
A=open('include/generated/autoconf.h').read()
BITS=sys.argv[2].split(',')
print('bits',BITS)
def one(v):
    i,on=v;t='/tmp/v%d'%i;os.makedirs(t+'/generated') if not os.path.exists(t+'/generated') else 0
    a=A
    for g,o in zip(BITS,on):
      for x in g.split('+'):
        a=re.sub(r'^#define CONFIG_%s 1\n'%x,'',a,flags=re.M)
        if o:a+='#define CONFIG_%s 1\n'%x
    open(t+'/generated/autoconf.h','w').write(a)
    cc=c.split(' ',1);cmd=cc[0]+' -I'+t+' '+cc[1]+' -E -D__GENKSYMS__ -o '+t+'/x.i 2>/dev/null'
    if subprocess.call(cmd,shell=True):return (-1,0,on)
    x='\n'.join(l for l in open(t+'/x.i').read().split('\n') if not l.startswith('#'))
    o=subprocess.Popen(['/k/out/scripts/genksyms/genksyms'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE).communicate(x)[0]
    D=dict((a,int(h,16)) for a,h in re.findall(r'__crc_(\S+) = (0x[0-9a-f]+)',o))
    shutil.rmtree(t,True)
    return (sum(R.get(k)==w for k,w in D.items()),len(D),on)
V=list(enumerate(itertools.product((0,1),repeat=len(BITS))))
P=multiprocessing.Pool(10);res=[]
for r in P.imap_unordered(one,V,4):
    res.append(r)
    if r[1] and r[0]==r[1]:
        print('FULL',[x for x,o in zip(BITS,r[2]) if o]);sys.stdout.flush()
res.sort(key=lambda r:-r[0])
for m,n,on in res[:6]:print(m,'/',n,[x for x,o in zip(BITS,on) if o])
