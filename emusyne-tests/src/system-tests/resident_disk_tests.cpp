#include "helpers/resident_disk.h"
#include <array>
#include <cstdio>
#include <limits>

namespace {
unsigned checks{},failures{};
void check(bool good,const char *label) {
    ++checks;if(!good){++failures;std::fprintf(stderr,"FAIL %s\n",label);}
}
}

int main() {
    std::string error;storage::resident_disk disk;
    std::vector<u8> raw(65536+512,0x63);check(disk.load_raw(raw,error),"partial final raw cluster");
    std::array<u8,512> patch;patch.fill(0x17);
    check(disk.write(65536,patch) && disk.dirty_clusters()==1,"write final raw cluster");
    patch.fill(0);check(disk.read(65536,patch) && patch.front()==0x17 && patch.back()==0x17,"read raw overlay");
    check(raw.back()==0x63,"raw caller bytes unchanged");
    std::array<u8,1024> span;span.fill(0xad);
    check(disk.write(65536-512,span) && disk.dirty_clusters()==2,"cross-cluster session write");
    std::vector<u8> all(raw.size());check(disk.read(0,all),"whole disk read");
    bool same=true;
    for(size_t n=0;n<all.size();++n)same&=all[n]==(n>=65536-512?0xad:0x63);
    check(same,"overlay preserves unwritten bytes");
    std::array<u8,512> read{};const auto old=read;
    check(!disk.read(disk.size()-511,read) && read==old,"out-of-range read does not alter destination");
    check(!disk.write(disk.size()-511,read) && disk.dirty_clusters()==2,"out-of-range write changes nothing");
    check(!disk.read(std::numeric_limits<u64>::max(),read),"offset overflow rejected");
    check(disk.read(disk.size(),{}) && disk.write(disk.size(),{}),"empty transfer at end");
    check(!disk.read(disk.size()+1,{}),"empty transfer past end rejected");
    check(!disk.load_raw(std::vector<u8>(513),error) && disk.size()==raw.size(),"invalid raw load preserves mount");
    storage::resident_disk empty;check(!empty.read(0,patch) && !empty.write(0,patch),"unmounted transfers rejected");
    std::printf("Resident disk checks=%u failures=%u\n",checks,failures);return failures?1:0;
}
