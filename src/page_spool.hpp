#pragma once
#include "omniocr/core.hpp"
#include "memory_budget.hpp"
#include <fstream>

namespace omniocr {
// Private lossless page format; public schema selection happens after merging.
class PageSpool {
    fs::path dir_;
    fs::path path(int n) const { return dir_/std::to_string(n); }
    Page read(int n) const {
        throw_if_cancelled();
        std::ifstream in(path(n));
        int w,h;
        if (!(in>>w>>h)) throw std::runtime_error("invalid spool page");
        Page p{n,w,h,{}};
        std::string line;
        std::getline(in,line);
        while (std::getline(in,line)) {
            auto a=Json::parse(line);
            Region r;
            auto& b=r.box;
            a.at(0).get_to(b.type); a.at(1).get_to(b.raw_type); a.at(2).get_to(b.bbox);
            a.at(3).get_to(b.score); a.at(4).get_to(b.order); a.at(5).get_to(b.rotation);
            if (!a.at(6).is_null()) b.reading_order=a.at(6).get<int>();
            a.at(7).get_to(b.source_index); a.at(8).get_to(b.polygon);
            if (!a.at(9).is_null()) b.crop_bbox=a.at(9).get<std::array<double,4>>();
            b.provenance=std::move(a.at(10)); b.extensions=std::move(a.at(11));
            a.at(12).get_to(r.model); a.at(13).get_to(r.text); a.at(14).get_to(r.raw_text);
            a.at(15).get_to(r.error); a.at(16).get_to(r.asset);
            p.regions.push_back(std::move(r));
        }
        if (!in.eof() || in.bad()) throw std::runtime_error("spool read failed");
        return p;
    }
public:
    explicit PageSpool(const fs::path& out) : dir_(out/".pages") { fs::create_directories(dir_); }
    ~PageSpool() { std::error_code ec; fs::remove_all(dir_,ec); }
    uint64_t write(const Page& p) const {
        std::ofstream out;
        out.exceptions(std::ios::failbit|std::ios::badbit);
        out.open(path(p.number));
        out<<p.width<<' '<<p.height<<'\n';
        for (const auto& r:p.regions) {
            throw_if_cancelled();
            const auto& b=r.box;
            out<<Json::array({b.type,b.raw_type,b.bbox,b.score,b.order,b.rotation,
                b.reading_order?Json(*b.reading_order):Json(nullptr),b.source_index,b.polygon,
                b.crop_bbox?Json(*b.crop_bbox):Json(nullptr),b.provenance,b.extensions,
                r.model,r.text,r.raw_text,r.error,r.asset})<<'\n';
        }
        out.close();
        return fs::file_size(path(p.number));
    }
    void finish(int count,const std::string& source,const Json& post,int schema,
                uint64_t workspace) const {
        const auto out=dir_.parent_path();
        const bool merge=post.value("cross_page_tables",Json::object()).value("enabled",false);
        bool v2=false;
        auto check=[&](uint64_t bytes) {
            if (memory::mul(bytes,10)>workspace)
                throw std::runtime_error("spooled page or merged table exceeds finalize budget");
        };
        for (int n=1;n<=count;++n) {
            check(fs::file_size(path(n)));
            if (merge && n>1) {
                Document pair;
                auto prev=read(n-1);
                int root=0;
                for (const auto& r:prev.regions)
                    if (r.box.extensions.contains("omniocr.merged_into"))
                        root=r.box.extensions.at("omniocr.merged_into").at("page").get<int>();
                if (root>0 && root<n-1) {
                    check(fs::file_size(path(root))+fs::file_size(path(n-1))+fs::file_size(path(n)));
                    pair.pages.push_back(read(root));
                    pair.pages.emplace_back(); // isolate root from the adjacent pair
                } else check(fs::file_size(path(n-1))+fs::file_size(path(n)));
                pair.pages.push_back(std::move(prev));
                pair.pages.push_back(read(n));
                postprocess_document(pair,post);
                for (const auto& p:pair.pages) if (p.number) {
                    check(write(p));
                    if (!schema && !v2) v2=document_json(Document{"",{p}})["schema_version"]==2;
                }
            } else if (!schema && !v2) v2=document_json(Document{"",{read(n)}})["schema_version"]==2;
        }
        if (!schema) schema=v2?2:1;
        std::ofstream json,md;
        json.exceptions(std::ios::failbit|std::ios::badbit);
        md.exceptions(std::ios::failbit|std::ios::badbit);
        json.open(out/"result.json.tmp");
        md.open(out/"result.md.tmp");
        json<<"{\"schema_version\":"<<schema<<",\"source\":"<<Json(source)
            <<",\"coordinate_system\":\"page_pixels_xyxy\",\"pages\":[";
        for (int n=1;n<=count;++n) {
            Document doc;
            doc.pages.push_back(read(n));
            if (n>1) json<<',';
            json<<document_json(doc,schema).at("pages").at(0);
            md<<document_markdown(doc);
        }
        json<<"]}";
        json.close(); md.close();
        fs::rename(out/"result.json.tmp",out/"result.json");
        fs::rename(out/"result.md.tmp",out/"result.md");
    }
};
}
