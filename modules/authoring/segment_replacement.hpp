#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "asset_vfs.hpp"
#include "scene_uuid.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace nane::storage {

// The original is never opened for writing. Existing mounts keep their handles
// to the old file, including after the directory entry has been replaced.
class SegmentReplacement {
    struct Close { void operator()(void* handle) const noexcept { CloseHandle(handle); } };
    using File=std::unique_ptr<void,Close>;
    std::filesystem::path path_,temporary_;
    File source_,staged_;
    std::uint64_t size_{};
    AssetBytes rename_;
    bool installed_{};

    void require(bool ok,std::string_view operation) const {
        if (!ok) throw std::runtime_error(std::string(operation)+": "+content_name(path_));
    }
    File open(DWORD access,DWORD sharing,DWORD mode,const std::filesystem::path& path) const {
        const auto handle=CreateFileW(path.c_str(),access,sharing,nullptr,mode,
                                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
        if (handle==INVALID_HANDLE_VALUE) {
            const auto code=GetLastError();
            throw std::runtime_error("Cannot open segment "+content_name(path)+", Win32 error "+std::to_string(code));
        }
        return File(handle);
    }
    BY_HANDLE_FILE_INFORMATION identity(const File& file) const {
        BY_HANDLE_FILE_INFORMATION info{};
        require(GetFileInformationByHandle(file.get(),&info) && info.nNumberOfLinks==1 &&
                !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY |
                                           FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ENCRYPTED)),
                "Linked, read-only or invalid Dev segment");
        return info;
    }
    void check_path(const File& expected) const {
        const auto current=open(FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                                OPEN_EXISTING,path_);
        const auto a=identity(expected),b=identity(current);
        require(a.dwVolumeSerialNumber==b.dwVolumeSerialNumber && a.nFileIndexHigh==b.nFileIndexHigh &&
                a.nFileIndexLow==b.nFileIndexLow && ((std::uint64_t{b.nFileSizeHigh}<<32)|b.nFileSizeLow)==size_,
                "Dev segment changed during removal");
    }
    void seek(const File& file,std::uint64_t offset) const {
        LARGE_INTEGER cursor{};
        cursor.QuadPart=static_cast<LONGLONG>(offset);
        require(SetFilePointerEx(file.get(),cursor,nullptr,FILE_BEGIN)!=0,"Cannot seek Dev segment");
    }
    void read(const File& file,AssetBytes& buffer,DWORD count) const {
        DWORD got{};
        require(ReadFile(file.get(),buffer.data(),count,&got,nullptr) && got==count,"Incomplete segment read");
    }
public:
    using Ranges=std::map<std::uint64_t,std::uint64_t>; // offset -> length
    explicit SegmentReplacement(std::filesystem::path path)
        : path_(std::move(path)),source_(open(GENERIC_READ|DELETE,FILE_SHARE_READ|FILE_SHARE_DELETE,
                                              OPEN_EXISTING,path_)) {
        const auto info=identity(source_);
        size_=(std::uint64_t{info.nFileSizeHigh}<<32)|info.nFileSizeLow;
        require(size_>=24 && size_<=INT64_MAX,"Invalid Dev segment length");
        DWORD flags{};
        require(GetVolumeInformationByHandleW(source_.get(),nullptr,0,nullptr,nullptr,&flags,nullptr,0) &&
                (flags&FILE_SUPPORTS_POSIX_UNLINK_RENAME),"Filesystem cannot replace open Dev segments safely");
    }
    SegmentReplacement(const SegmentReplacement&)=delete;
    SegmentReplacement& operator=(const SegmentReplacement&)=delete;
    SegmentReplacement(SegmentReplacement&&) noexcept=default;
    SegmentReplacement& operator=(SegmentReplacement&&)=delete;
    ~SegmentReplacement() noexcept {
        if (!staged_ || installed_) return;
        FILE_DISPOSITION_INFO discard{TRUE};
        if (!SetFileInformationByHandle(staged_.get(),FileDispositionInfo,&discard,sizeof discard))
            std::fprintf(stderr,"Failed to discard staged Dev segment %ls\n",temporary_.c_str());
    }
    void prepare(const Ranges& ranges) {
        check_path(source_);
        temporary_=path_.parent_path()/(".purge-"+format_scene_uuid(generate_scene_uuid())+".tmp");
        staged_=open(GENERIC_READ|GENERIC_WRITE|DELETE,FILE_SHARE_READ,CREATE_NEW,temporary_);
        constexpr DWORD batch=4U<<20;
        AssetBytes data(batch),actual(batch);
        // Read the flushed candidate back independently, checking even headers,
        // gaps and orphaned data outside the explicitly retired intervals.
        for (const bool verify:{false,true}) {
            seek(source_,0);
            seek(staged_,0);
            std::uint64_t cursor=0;
            auto transfer=[&](std::uint64_t end,bool zero) {
                require(end>=cursor && end<=size_,"Invalid retired range");
                if (zero) seek(source_,end);
                while (cursor<end) {
                    const auto count=static_cast<DWORD>(std::min<std::uint64_t>(end-cursor,batch));
                    if (zero) std::fill_n(data.begin(),count,std::uint8_t{});
                    else read(source_,data,count);
                    if (verify) {
                        read(staged_,actual,count);
                        require(std::memcmp(data.data(),actual.data(),count)==0,"Staged segment verification failed");
                    } else {
                        DWORD written{};
                        require(WriteFile(staged_.get(),data.data(),count,&written,nullptr) && written==count,
                                "Incomplete segment write");
                    }
                    cursor+=count;
                }
            };
            for (const auto& [offset,length]:ranges) {
                require(offset>=24 && offset<=size_ && length && length<=size_-offset,"Invalid retired extent");
                transfer(offset,false);
                transfer(offset+length,true);
            }
            transfer(size_,false);
            if (!verify) require(FlushFileBuffers(staged_.get())!=0,"Cannot flush staged segment");
        }
        const auto& name=path_.native();
        require(name.size()<=32767,"Oversized segment path");
        FILE_RENAME_INFO info{};
        info.Flags=FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
        info.FileNameLength=static_cast<DWORD>(name.size()*sizeof(wchar_t));
        rename_.resize(sizeof info+info.FileNameLength);
        std::memcpy(rename_.data(),&info,sizeof info);
        std::memcpy(std::span(rename_).subspan(offsetof(FILE_RENAME_INFO,FileName)).data(),name.data(),info.FileNameLength);
    }
    void install() {
        check_path(source_);
        if (!SetFileInformationByHandle(staged_.get(),FileRenameInfoEx,rename_.data(),static_cast<DWORD>(rename_.size()))) {
            const auto code=GetLastError();
            throw std::runtime_error("Cannot replace "+content_name(path_)+", Win32 error "+std::to_string(code));
        }
        installed_=true;
        check_path(staged_);
    }
    void verify_zeroes(const Ranges& ranges) const {
        const auto file=open(GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,OPEN_EXISTING,path_);
        AssetBytes data(1U<<20);
        for (const auto& [offset,length]:ranges) {
            seek(file,offset);
            for (auto left=length;left;) {
                const auto count=static_cast<DWORD>(std::min<std::uint64_t>(left,data.size()));
                read(file,data,count);
                require(std::all_of(data.begin(),data.begin()+count,[](auto value){return value==0;}),
                        "Non-zero bytes in retired extent");
                left-=count;
            }
        }
    }
};

} // namespace nane::storage
#endif
