import re,subprocess,itertools,multiprocessing
R={};B={}
for p,d in (('/s/radio.symvers',R),('/k/out/Module.symvers',B)):
    for l in open(p):
        f=l.split('\t');d[f[1]]=int(f[0],16)
T=open('/k/base.i').read(); old=open('/k/dn.txt').read(); assert old in T
G='/k/out/scripts/genksyms/genksyms'; KEY='of_find_node_by_phandle'
base=['const char *name;','const char *type;','phandle phandle;','const char *full_name;','struct property *properties;','struct property *deadprops;','struct device_node *parent;','struct device_node *child;','struct device_node *sibling;','struct device_node *next;','struct device_node *allnext;','struct proc_dir_entry *pde;','struct kref kref;','unsigned long _flags;','void *data;']
E=[('a','FWNODE_INVALID = 0, FWNODE_OF, FWNODE_ACPI,'),('a2','FWNODE_INVALID = 0, FWNODE_OF, FWNODE_ACPI'),('b','FWNODE_INVALID = 0, FWNODE_OF, FWNODE_ACPI, FWNODE_PDATA,'),('b2','FWNODE_INVALID = 0, FWNODE_OF, FWNODE_ACPI, FWNODE_PDATA'),('c','FWNODE_INVALID = 0, FWNODE_OF, FWNODE_ACPI, FWNODE_ACPI_DATA, FWNODE_PDATA,'),('d','FWNODE_INVALID = 0, FWNODE_OF, FWNODE_ACPI, FWNODE_ACPI_DATA, FWNODE_PDATA, FWNODE_IRQCHIP,'),('e','FWNODE_INVALID, FWNODE_OF, FWNODE_ACPI, FWNODE_PDATA,'),('f','FWNODE_INVALID, FWNODE_OF, FWNODE_ACPI,')]
H=[('t','enum fwnode_type type;'),('ts','enum fwnode_type type; struct fwnode_handle *secondary;')]
vs=[('base',T)]
def mk(fields,pre=''):
    return T.replace(old,pre+'struct device_node {\n'+'\n'.join(fields)+'\n};')
var=[]
def bodies():
    yield 'plain',base,''
    for drop in (['struct device_node *allnext;'],['struct proc_dir_entry *pde;'],['struct device_node *next;']):
        yield 'drop:'+drop[0],[f for f in base if f not in drop],''
    yield 'kobj-add',base[:11]+['struct kobject kobj;']+base[11:],''
    yield 'kobj-for-pde',base[:11]+['struct kobject kobj;']+base[12:],''
for ename,e in E:
  for hn,h in H:
    pre='enum fwnode_type { %s };\nstruct fwnode_handle { %s };\n'%(e,h)
    for bn,b,_ in bodies():
      for pos in range(0,len(b)+1):
        var.append(('%s/%s/%s/pos%d'%(ename,hn,bn,pos),b[:pos]+['struct fwnode_handle fwnode;']+b[pos:],pre))
for bn,b,_ in bodies(): var.append((bn+'/nofw',b,''))
def run(v):
    n,f,p=v
    o=subprocess.Popen([G],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE).communicate(mk(f,p))[0]
    d=dict((a,int(c,16)) for a,c in re.findall(r'__crc_(\S+) = (0x[0-9a-f]+)',o))
    good=[k for k in d if R.get(k)==d[k]]
    return n,d.get(KEY),len(good),len(d)
o=subprocess.Popen([G],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE).communicate(T)[0]
d=dict((a,int(c,16)) for a,c in re.findall(r'__crc_(\S+) = (0x[0-9a-f]+)',o))
print('sanity: baseline exports',len(d),'equal to build',sum(B.get(k)==v for k,v in d.items()),'radio match',sum(R.get(k)==v for k,v in d.items()),'target',hex(R[KEY]),'ours',hex(d[KEY]))
print('variants',len(var))
P=multiprocessing.Pool(10);res=[];hit=[]
for r in P.imap_unordered(run,var,8):
    res.append(r)
    if r[1]==R[KEY]:hit.append(r);print('HIT',r)
res.sort(key=lambda x:-x[2]);print('best',res[:8]);print('hits',len(hit))
