/* gk A690 live-proof extensions, ported onto the A740 VM model (experiment only). Included inside the class. */
bool panelWc(uint64_t h,uint64_t va,uint64_t bytes,PanelCheck check);
bool panelMapping(uint64_t h,uint64_t va,uint64_t bytes,uint64_t *stamp,bool publish,
                  PanelCheck check=nullptr,PanelCheck software=nullptr,bool *usesSoftware=nullptr);
template<class Matches>
bool compositorSource(uint64_t first,uint64_t limit,size_t bytes,Matches matches,
                      uint64_t &va,uint64_t &handle,bool &coherent) const {
    if (!attached_ || poisoned_ || limit<=first || !bytes || bytes>limit-first) return false;
    for (size_t n=0;n<high_;++n) {
        const Mapping &m=mappings_[n];
        if (!m.handle || !m.memory || !(m.permissions&ArmSmmu4KRead) ||
            m.iova<first || m.iova>limit-bytes || m.memory->quarantined() ||
            !m.memory->imported() || m.memory->bytes()<bytes) continue;
        if (!matches(m.memory->spans(),m.memory->spanCount())) continue;
        va=m.iova;
        handle=m.handle;
        coherent=coherentOutput(handle);
        return true;
    }
    return false;
}
bool markKernelManaged(uint64_t) {return false;}
