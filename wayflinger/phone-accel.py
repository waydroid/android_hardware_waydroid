# Virtual accelerometer: repeats "x y z" (mG) from /run/vm-accel, with jitter so evdev passes it on.
import fcntl,os,struct,time
fd=os.open('/dev/uinput',os.O_WRONLY|os.O_NONBLOCK)
io=fcntl.ioctl
io(fd,0x40045564,3)
for a in (0,1,2): io(fd,0x40045567,a)
io(fd,0x4004556e,6)
lo=[-2000]*3+[0]*61; hi=[2000]*3+[0]*61
os.write(fd,b'vm-accel'.ljust(80,b'\0')+struct.pack('HHHHi',6,1,1,1,0)+struct.pack('64i',*hi)+struct.pack('64i',*lo)+b'\0'*512)
io(fd,0x5501); n=0; v=[0,1000,0]
while True:
    n^=1
    try: x,y,z=map(int,open('/run/vm-accel').read().split()); v=[x,y,z]
    except (OSError,ValueError): pass # being rewritten
    for i in range(3): os.write(fd,struct.pack('llHHi',0,0,3,i,v[i]+n))
    os.write(fd,struct.pack('llHHi',0,0,0,0,0)); time.sleep(.05)
