import sys,collections
def load(p):
    d={}
    for l in open(p):
        f=l.rstrip('\n').split('\t')
        if len(f)>=3: d[f[1]]=(int(f[0],16),f[2],f[3] if len(f)>3 else '')
    return d
R=load(sys.argv[1]);B=load(sys.argv[2])
both=[k for k in R if k in B]; same=[k for k in both if R[k][0]==B[k][0]]; diff=[k for k in both if R[k][0]!=B[k][0]]
print('radio',len(R),'built',len(B),'common',len(both),'match',len(same),'differ',len(diff),'pct %.1f'%(100.*len(same)/max(1,len(both))))
print('radio-only',len(R)-len(both),'built-only',len(B)-len(both))
print('radio zero-CRC among differ',sum(R[k][0]==0 for k in diff),'built zero',sum(B[k][0]==0 for k in diff))
c=collections.Counter('/'.join(R[k][1].split('/')[:3]) for k in diff); print('differ by radio owner',c.most_common(12))
print('differ sample',sorted(diff)[:50])
ro=[k for k in R if k not in B]; c=collections.Counter(R[k][1].split('/')[0] if R[k][1]!='vmlinux' else 'vmlinux' for k in ro); print('radio-only owners',c.most_common(8)); print('radio-only vmlinux',sorted(k for k in ro if R[k][1]=='vmlinux')[:60])
bo=[k for k in B if k not in R]; c=collections.Counter('/'.join(B[k][1].split('/')[:2]) for k in bo); print('built-only owners',c.most_common(12)); print('built-only sample',sorted(bo)[:40])
for name in 'usb_submit_urb usb_register_driver usb_control_msg register_netdev register_netdevice alloc_etherdev_mqs netif_rx_ni __netif_schedule __netdev_alloc_skb dev_queue_xmit kfree_skb skb_put sock_register netlink_unicast __genl_register_family genlmsg_put request_firmware crypto_alloc_base module_layout hci_register_dev hci_alloc_dev'.split():
    print(name, hex(R[name][0]) if name in R else None, hex(B[name][0]) if name in B else None, 'OK' if name in R and name in B and R[name][0]==B[name][0] else 'DIFF')
