// onnxdump.cpp - read-only ONNX model inspector (no Python / protobuf library needed).
//   onnxdump.exe <model.onnx> [node-name-or-op-type ...]
// Prints the opset, then every node (or only the named ones / op types) with its inputs, outputs and attributes.
// Decodes just enough of the protobuf wire format: ModelProto -> GraphProto -> NodeProto / AttributeProto.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct Reader
{
    const uint8_t* p;
    const uint8_t* end;
    bool More() const { return p < end; }
    uint64_t Varint()
    {
        uint64_t v = 0;
        int shift = 0;
        while (p < end)
        {
            uint8_t b = *p++;
            v |= uint64_t(b & 0x7F) << shift;
            if (!(b & 0x80)) break;
            shift += 7;
        }
        return v;
    }
    // Returns field number and wire type; for length-delimited fields sets sub to the payload.
    bool Field(int& num, int& wt, Reader& sub, uint64_t& val)
    {
        if (!More()) return false;
        uint64_t key = Varint();
        num = int(key >> 3);
        wt = int(key & 7);
        if (wt == 0) val = Varint();
        else if (wt == 2) { uint64_t len = Varint(); sub = {p, p + len}; p += len; }
        else if (wt == 5) { val = *reinterpret_cast<const uint32_t*>(p); p += 4; }
        else if (wt == 1) { val = *reinterpret_cast<const uint64_t*>(p); p += 8; }
        else return false;
        return true;
    }
    std::string Str() const { return std::string(reinterpret_cast<const char*>(p), end - p); }
};

static std::string Attr(Reader r)
{
    std::string name, out;
    int num, wt; Reader sub{}; uint64_t val = 0;
    std::vector<std::string> parts;
    while (r.Field(num, wt, sub, val))
    {
        char buf[64];
        switch (num)
        {
        case 1: name = sub.Str(); break;                                   // name
        case 2: { float f; uint32_t u = uint32_t(val); memcpy(&f, &u, 4); snprintf(buf, 64, "%g", f); parts.push_back(buf); } break; // f
        case 3: snprintf(buf, 64, "%lld", (long long)val); parts.push_back(buf); break;  // i
        case 4: parts.push_back("\"" + sub.Str() + "\""); break;          // s
        case 7: if (wt == 2) { while (sub.More()) { float f = *reinterpret_cast<const float*>(sub.p); sub.p += 4; snprintf(buf, 64, "%g", f); parts.push_back(buf); } }
                else { float f; uint32_t u = uint32_t(val); memcpy(&f, &u, 4); snprintf(buf, 64, "%g", f); parts.push_back(buf); } break; // floats
        case 8: if (wt == 2) { while (sub.More()) { snprintf(buf, 64, "%lld", (long long)sub.Varint()); parts.push_back(buf); } }
                else { snprintf(buf, 64, "%lld", (long long)val); parts.push_back(buf); } break; // ints
        case 5: parts.push_back("<tensor>"); break;
        case 6: parts.push_back("<graph>"); break;
        default: break;
        }
    }
    out = name + "=";
    for (size_t i = 0; i < parts.size(); ++i) out += (i ? "," : "") + parts[i];
    return out;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: onnxdump <model.onnx> [names/op types]\n"); return 2; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { printf("cannot open\n"); return 1; }
    std::vector<uint8_t> data;
    uint8_t buf[1 << 16];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) data.insert(data.end(), buf, buf + n);
    fclose(f);
    std::vector<std::string> filter(argv + 2, argv + argc);

    Reader model{data.data(), data.data() + data.size()};
    int num, wt; Reader sub{}; uint64_t val = 0;
    int nodeCount = 0;
    while (model.Field(num, wt, sub, val))
    {
        if (num == 8) // opset_import
        {
            Reader o = sub; int n2, w2; Reader s2{}; uint64_t v2 = 0; std::string dom; long long ver = 0;
            while (o.Field(n2, w2, s2, v2)) { if (n2 == 1) dom = s2.Str(); if (n2 == 2) ver = (long long)v2; }
            printf("opset: domain '%s' version %lld\n", dom.c_str(), ver);
        }
        if (num != 7) continue; // graph
        Reader g = sub;
        int gn, gw; Reader gs{}; uint64_t gv = 0;
        while (g.Field(gn, gw, gs, gv))
        {
            if (gn != 1) continue; // node
            ++nodeCount;
            Reader nd = gs;
            std::vector<std::string> ins, outs, attrs;
            std::string name, op;
            int nn, nw; Reader ns{}; uint64_t nv = 0;
            while (nd.Field(nn, nw, ns, nv))
            {
                if (nn == 1) ins.push_back(ns.Str());
                else if (nn == 2) outs.push_back(ns.Str());
                else if (nn == 3) name = ns.Str();
                else if (nn == 4) op = ns.Str();
                else if (nn == 5) attrs.push_back(Attr(ns));
            }
            bool show = filter.empty();
            for (auto& x : filter) if (x == name || x == op) show = true;
            if (!show) continue;
            printf("%-16s %-14s in[", name.c_str(), op.c_str());
            for (size_t i = 0; i < ins.size(); ++i) printf("%s%s", i ? ", " : "", ins[i].c_str());
            printf("] out[");
            for (size_t i = 0; i < outs.size(); ++i) printf("%s%s", i ? ", " : "", outs[i].c_str());
            printf("]");
            for (auto& a : attrs) printf("  %s", a.c_str());
            printf("\n");
        }
    }
    printf("(%d nodes in graph)\n", nodeCount);
    return 0;
}
