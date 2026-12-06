"""Exercise actual candidate selector against synthetic data; no hardware claims."""
from pathlib import Path
import tempfile, subprocess
s=Path('main/core/tuner.cpp').read_text()
a=s.index('static int weak_chip_vs_peers('); b=s.index('// A weak-chip recovery',a)
code=r'''#include <cmath>
#include <cassert>
#include <iostream>
using std::isfinite;
#define AF_NUM_ASICS 8
#define CHIP_STEP 12
#define CHIP_MAX_MHZ 48
#define WEAK_PEER_RATIO 0.96f
int offsets[8]; float ghs[8];
namespace board { int freq_mhz(){return 720;} int clamp_freq(int x){return x<600?600:x>800?800:x;} }
namespace asic { int chip_offset(int i){return offsets[i];} }
namespace miner { float window_chip_ghs(int i){return ghs[i];} }
'''+s[a:b]+r'''
int main(){int cases=0;for(int k=0;k<8;++k){for(int off=0;off>=-48;off-=12){for(int i=0;i<8;++i){offsets[i]=0;ghs[i]=720*2.0f;}offsets[k]=off;ghs[k]=(720+off)*1.8f;float ratio;assert(weak_chip_vs_peers(8,ratio)==(off==-48?-1:k));++cases;}}std::cout<<cases<<" candidate/negative-boundary cases passed\n";}
'''
with tempfile.TemporaryDirectory() as d:
 p=Path(d)/'t.cpp';p.write_text(code); exe=Path(d)/'t';subprocess.run(['g++','-std=c++17',str(p),'-o',str(exe)],check=True);subprocess.run([str(exe)],check=True)
