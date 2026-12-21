import sys,wave,math,struct,subprocess,os
out=sys.argv[1];R=22050
N={'C':60,'D':62,'E':64,'F':65,'G':67,'A':69,'B':71}
T={'plate1/happy':(150,'C E G E C E G E D F A F D F A F'),'plate1/steps':(190,'C D E F G A B G F E D C D E F G'),'plate1/bounce':(120,'G C G C A D A D B E B E C G C G'),
   'plate2/slow':(70,'A E A C D A F E'),'plate2/night':(90,'E G B G A C E C D F A F E G B G'),'plate2/wave':(110,'A B C D E D C B A G A B C B A G')}
for k,(bpm,mel) in T.items():
    samples=[];beat=60/bpm;base=-12 if k.startswith('plate2') else 0
    ns=mel.split();t=0
    while t<8:
        for n in ns:
            f=440*2**((N[n]+base-69)/12);L=int(R*beat)
            for i in range(L):
                e=min(i/400,1)*math.exp(-3*i/L);s=i/R
                samples.append(int(11000*e*(math.sin(2*math.pi*f*s)+.3*math.sin(4*math.pi*f*s))))
            t+=beat
            if t>=8:break
    w=f'{out}/{k}.wav'
    with wave.open(w,'wb') as o:o.setnchannels(1);o.setsampwidth(2);o.setframerate(R);o.writeframes(struct.pack(f'<{len(samples)}h',*samples))
    subprocess.run(['ffmpeg','-y','-loglevel','error','-i',w,'-b:a','48k','-map_metadata','-1','-id3v2_version','0',f'{out}/{k}.mp3'],check=True);os.remove(w)
