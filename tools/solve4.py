import re,subprocess,itertools,multiprocessing,os,shutil
R={}
for l in open('/s/radio.symvers'):
    f=l.split('\t');R[f[1]]=int(f[0],16)
os.chdir('/k/out');SRC='drivers/char/misc';d,b=os.path.split(SRC)
c=open('%s/.%s.o.cmd'%(d,b)).readline().split(':=',1)[1].strip()
c=re.sub(r'-Wp,-MD,\S+','',c);c=re.sub(r'\s-c\s+-o\s+\S+',' ',c).replace(' -g ',' ')
A=open('include/generated/autoconf.h').read()
BITS='PM_CLK PM_GENERIC_DOMAINS ARM_DMA_USE_IOMMU DMA_CMA PINCTRL'.split()
print([(x,bool(re.search(r'^#define CONFIG_%s 1$'%x,A,re.M))) for x in BITS])
FW='enum fwnode_type { FWNODE_INVALID = 0, FWNODE_OF, FWNODE_ACPI, FWNODE_PDATA, };\nstruct fwnode_handle { enum fwnode_type type; struct fwnode_handle *secondary; };\n'
G='/k/out/scripts/genksyms/genksyms'
def crcs(x):
    o=subprocess.Popen([G],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE).communicate(x)[0]
    return dict((a,int(h,16)) for a,h in re.findall(r'__crc_(\S+) = (0x[0-9a-f]+)',o))
def job(v):
    i,on=v;t='/tmp/w%d'%i;os.makedirs(t+'/generated');a=A
    for x,o in zip(BITS,on):
        a=re.sub(r'^#define CONFIG_%s 1\n'%x,'',a,flags=re.M)
        if o:a+='#define CONFIG_%s 1\n'%x
    open(t+'/generated/autoconf.h','w').write(a);cc=c.split(' ',1)
    if subprocess.call(cc[0]+' -I'+t+' '+cc[1]+' -E -D__GENKSYMS__ -o '+t+'/x.i 2>/dev/null',shell=True):return []
    T='\n'.join(l for l in open(t+'/x.i').read().split('\n') if not l.startswith('#'));shutil.rmtree(t,True)
    m=re.search(r'struct device \{.*?\n\};',T,re.S);s=m.group(0)
    lines=s.split('\n');idx=[n for n,l in enumerate(lines) if l.strip().endswith(';') and n<len(lines)-1]
    out=[]
    acpi=[n for n in idx if 'acpi_node' in lines[n]]
    for drop in (0,1):
      L=[l for n,l in enumerate(lines) if not(drop and n in acpi)]
      for p in range(1,len(L)):
        if L[p-1].rstrip().endswith((';','{')):
          N=L[:p]+[' struct fwnode_handle *fwnode;']+L[p:]
          for pre in ('',FW,'struct fwnode_handle;\n'):
            D=crcs(T.replace(s,pre+'\n'.join(N)))
            out.append((sum(R.get(k)==w for k,w in D.items()),len(D),[x for x,o in zip(BITS,on) if o],'drop-acpi' if drop else 'keep',L[p-1].strip()[:40],len(pre)))
    return sorted(out,key=lambda r:-r[0])[:3]
P=multiprocessing.Pool(10);res=[]
for r in P.imap_unordered(job,list(enumerate(itertools.product((0,1),repeat=len(BITS))))):res+=r
res.sort(key=lambda r:-r[0])
for r in res[:8]:print(r)
print('radio target',hex(R['misc_register']))
