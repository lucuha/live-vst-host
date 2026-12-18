#include "PluginFile.h"
#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <array>
 #include <vector>
#endif

juce::String hostfile::checkLegacyDll(const juce::File& file) {
   #if JUCE_WINDOWS
    using Offset = juce::int64;
    juce::FileInputStream input(file);
    if (input.failedToOpen()) return "Cannot open VST2 DLL: " + file.getFileName();
    const Offset length = input.getTotalLength();
    const auto read = [&](Offset pos, void* dst, size_t size) {
        return pos >= 0 && pos <= length && size <= size_t(length-pos)
            && input.setPosition(pos) && input.read(dst, int(size)) == int(size);
    };
    IMAGE_DOS_HEADER dos{};
    IMAGE_FILE_HEADER header{};
    DWORD signature{};
    const juce::String bad = "Not a supported Windows VST2 DLL: " + file.getFileName();
    if (!read(0,&dos,sizeof dos) || dos.e_magic!=IMAGE_DOS_SIGNATURE || dos.e_lfanew<sizeof dos
        || !read(dos.e_lfanew,&signature,sizeof signature) || signature!=IMAGE_NT_SIGNATURE
        || !read(Offset(dos.e_lfanew)+sizeof signature,&header,sizeof header)
        || !(header.Characteristics & IMAGE_FILE_DLL)) return bad;
    if (header.Machine!=IMAGE_FILE_MACHINE_AMD64) return "Requires a Windows x64 VST2 DLL (no bridging): " + file.getFileName();
    IMAGE_OPTIONAL_HEADER64 opt{};
    const Offset optPos = Offset(dos.e_lfanew)+sizeof signature+sizeof header;
    if (header.SizeOfOptionalHeader < sizeof opt || !read(optPos,&opt,sizeof opt)
        || opt.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC || opt.NumberOfRvaAndSizes<1
        || header.NumberOfSections==0 || header.NumberOfSections>96) return bad;
    std::vector<IMAGE_SECTION_HEADER> secs(header.NumberOfSections);
    if (!read(optPos+header.SizeOfOptionalHeader,secs.data(),secs.size()*sizeof(secs[0]))) return bad;
    const auto offsetOf = [&](DWORD rva, size_t needed, bool executable=false)->Offset {
        for (const auto& s : secs) {
            if (rva<s.VirtualAddress || (executable && !(s.Characteristics & IMAGE_SCN_MEM_EXECUTE))) continue;
            const Offset diff=Offset(rva)-s.VirtualAddress;
            if (diff<=s.SizeOfRawData && needed<=size_t(s.SizeOfRawData-diff))
                {
                    const Offset pos=Offset(s.PointerToRawData)+diff;
                    return pos<=length && needed<=size_t(length-pos) ? pos : -1;
                }
        }
        return -1;
    };
    const auto& dir=opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    IMAGE_EXPORT_DIRECTORY exports{};
    if (dir.Size<sizeof exports || !read(offsetOf(dir.VirtualAddress,sizeof exports),&exports,sizeof exports)
        || !exports.NumberOfNames || exports.NumberOfNames>65536 || !exports.NumberOfFunctions) return bad;
    std::vector<DWORD> names(exports.NumberOfNames);
    if (!read(offsetOf(exports.AddressOfNames,names.size()*sizeof(DWORD)),names.data(),names.size()*sizeof(DWORD))) return bad;
    constexpr char entry[]="VSTPluginMain";
    // The name table is sorted by the PE linker. A linear walk also handles
    // unsorted tables; reject missing ordinals, null entries and forwarded exports.
    const Offset ords = offsetOf(exports.AddressOfNameOrdinals,names.size()*sizeof(WORD));
    if (ords<0 || exports.NumberOfFunctions>65536) return bad;
    const Offset funcs = offsetOf(exports.AddressOfFunctions,size_t(exports.NumberOfFunctions)*sizeof(DWORD));
    if (funcs<0) return bad;
    for (size_t i=0;i<names.size();++i) {
        std::array<char,sizeof entry> name{};
        if (!read(offsetOf(names[i],name.size()),name.data(),name.size())
            || std::memcmp(name.data(),entry,name.size())!=0) continue;
        WORD ordinal{}; DWORD code{};
        if (!read(ords+Offset(i)*sizeof(WORD),&ordinal,sizeof ordinal) || ordinal>=exports.NumberOfFunctions
            || !read(funcs+Offset(ordinal)*sizeof(DWORD),&code,sizeof code) || !code
            || (code>=dir.VirtualAddress && Offset(code)<Offset(dir.VirtualAddress)+dir.Size)
            || offsetOf(code,1,true)<0) return bad;
        return {};
    }
    return "No VSTPluginMain export in " + file.getFileName();
   #else
    juce::ignoreUnused(file);
    return "VST2 DLLs require Windows x64";
   #endif
}
