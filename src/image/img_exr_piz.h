// Internal to img_exr_read.cpp. PIZ blocks have a compacted 16-bit alphabet,
// a canonical Huffman stream and one wavelet plane per word of each channel.
struct PizBits {
    const uint8_t* data;
    size_t remaining;
    unsigned have=0;
    uint64_t buffer=0;

    int Take(unsigned count) {
        if (remaining<count) return -1;
        while (have<count) { buffer=(buffer<<8)|*data++; have+=8; }
        remaining-=count;
        have-=count;
        return int((buffer>>have)&((1ull<<count)-1));
    }
};
bool PizWords(const uint8_t* src,size_t n,std::vector<uint16_t>& out,const Stop& stop) {
    if (n<20) return false;
    const char* h=reinterpret_cast<const char*>(src);
    int first=I(h),last=I(h+4),table=I(h+8),bits=I(h+12);
    if (first<0 || first>=last || last>65536 || table<1 || size_t(table)>n-20 ||
        bits<1 || size_t(bits)>(n-20-table)*8) return false;
    PizBits codebook{src+20,size_t(table)*8};
    std::vector<uint8_t> lengths(last+1);
    uint32_t count[59]{},start[59]{};
    for (int i=first;i<=last;) {
        int l=codebook.Take(6);
        if (l<0) return false;
        if (l>=59) {
            int extra=l==63?codebook.Take(8):0;
            int run=l-57+extra;
            if (extra<0 || run>last+1-i) return false;
            i+=run;
        } else {
            lengths[i++]=uint8_t(l);
            if (l) ++count[l];
        }
    }
    uint64_t base[59]{},next=0;
    uint32_t total=0;
    for (int i=58;i>0;--i) {
        base[i]=next;
        if (next+count[i]>(1ull<<i)) return false;
        next=(next+count[i])>>1;
        start[i]=total;
        total+=count[i];
    }
    if (!total) return false;
    std::vector<unsigned> symbols(total);
    uint32_t inserted[59]{};
    for (int i=first;i<=last;++i) if (auto l=lengths[i]) symbols[start[l]+inserted[l]++]=i;
    PizBits stream{src+20+table,size_t(bits)};
    size_t pos=0;
    while (stream.remaining) {
        if (!(pos&0xffff) && stop()) return false;
        uint64_t code=0;
        unsigned symbol=UINT_MAX;
        for (int len=1;len<=58;++len) {
            int bit=stream.Take(1);
            if (bit<0) return false;
            code=code*2+bit;
            uint64_t index=code-base[len];
            if (index<count[len]) { symbol=symbols[start[len]+index]; break; }
        }
        if (symbol==UINT_MAX || pos>=out.size()) return false;
        if (symbol==unsigned(last)) {
            int repeat=stream.Take(8);
            if (!pos || repeat<1 || size_t(repeat)>out.size()-pos) return false;
            auto previous=out[pos-1];
            std::fill_n(out.begin()+pos,repeat,previous);
            pos+=repeat;
        } else out[pos++]=uint16_t(symbol);
    }
    return pos==out.size();
}
void PizPlane(uint16_t* plane,int w,int h,int stride,bool compact) {
    auto pair=[compact](uint16_t& low,uint16_t& high) {
        if (compact) {
            int d=int16_t(high);
            int a=int16_t(low)+(d>>1)+(d&1);
            low=uint16_t(a); high=uint16_t(a-d);
        } else {
            auto b=uint16_t(low-(high>>1));
            low=uint16_t(high+b-32768); high=b;
        }
    };
    int size=1;
    while (size*2<=std::min(w,h)) size*=2;
    for (int step=size/2;step;step/=2) {
        int dx=step*stride,dy=w*dx;
        // A partial cell participates only at the next finer scale.
        int width=w-w%step,height=h-h%step;
        for (int y=0;y<height;y+=2*step) for (int x=0;x<width;x+=2*step) {
            auto a=plane+(y*w+x)*stride;
            if (y+step<height) {
                pair(a[0],a[dy]);
                if (x+step<width) { pair(a[dx],a[dx+dy]); pair(a[dy],a[dy+dx]); }
            }
            if (x+step<width) pair(a[0],a[dx]);
        }
    }
}
bool Piz(const Part& p,int w,int h,const std::vector<uint8_t>& src,std::string& raw,const Stop& stop) {
    if (src.size()<8) return false;
    int low=src[0]+src[1]*256,high=src[2]+src[3]*256;
    if (high>=8192 || low>8191 || src.size()<size_t(8+std::max(0,high-low+1))) return false;
    std::vector<uint16_t> lut{0};
    size_t off=4;
    for (int k=low;k<=high;++k,++off) for (int bit=0;bit<8;++bit)
        if ((src[off]&(1<<bit)) && (k || bit)) lut.push_back(uint16_t(k*8+bit));
    int n=I(reinterpret_cast<const char*>(src.data()+off)); off+=4;
    if (n<1 || size_t(n)>src.size()-off) return false;
    std::vector<uint16_t> words(raw.size()/2);
    if (!PizWords(src.data()+off,n,words,stop)) return false;
    auto part=words.data();
    for (auto& channel:p.channels) {
        if (stop()) return false;
        int stride=channel.type==1?1:2;
        for (int k=0;k<stride;++k) PizPlane(part+k,w,h,stride,lut.size()<=16384);
        for (int y=0;y<h;++y) {
            auto dst=raw.data()+(size_t(y)*p.bpp+channel.offset)*w;
            for (int x=0;x<w*stride;++x) {
                auto value=*part++;
                if (value>=lut.size()) return false;
                memcpy(dst+x*2,&lut[value],2);
            }
        }
    }
    return true;
}
