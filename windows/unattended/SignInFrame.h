#pragma once

#include "LocalProtocol.h"

namespace Unattended {

// 新登录组件仅在计时器查询时声明支持一次性预览。旧服务会忽略 Query 的 nonce。
// 拒绝、签入和预览三种答复互斥，预览不经过 Redeem。
inline constexpr std::uint64_t PreviewQuery = 0x5544505245560001ull;

struct SignInFrame {
    static constexpr int MaxWidth = 960;
    static constexpr int MaxHeight = 540;
    volatile LONG ready;
    int width;
    int height;
    std::uint32_t pixels[MaxWidth * MaxHeight];

    [[nodiscard]] bool usable() const {
        if (width < 64 || height < 64 || width > MaxWidth || height > MaxHeight) return false;
        // 不接受未绘制、纯色背景或只有零星像素的结果。
        int different = 0;
        for (int i = 1; i < width * height; ++i)
            if (((pixels[i] ^ pixels[0]) & 0xffffffu) && ++different >= 64) return true;
        return false;
    }
};

inline void previewName(std::uint64_t token, wchar_t (&name)[64]) {
    swprintf_s(name, L"Global\\UltraDesktop.SignIn.%016llx", token);
}

// 一张图对应一个随机命名、仅 SYSTEM 可访问的临时内存区，不创建文件。
class SignInSection {
    Handle mapping;
public:
    SignInFrame* frame{};
    ~SignInSection() { reset(); }
    void reset() {
        if (frame) UnmapViewOfFile(frame);
        frame = nullptr;
        mapping.reset();
    }
    [[nodiscard]] bool create(std::uint64_t token) {
        reset();
        if (!token) return false;
        wchar_t name[64]{};
        previewName(token, name);
        PSECURITY_DESCRIPTOR descriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)", SDDL_REVISION_1,
                                                                  &descriptor, nullptr)) return false;
        SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
        mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0,
                                         sizeof(SignInFrame), name));
        const auto result = GetLastError();
        LocalFree(descriptor);
        if (mapping && result != ERROR_ALREADY_EXISTS)
            frame = static_cast<SignInFrame*>(MapViewOfFile(mapping.value, FILE_MAP_WRITE, 0, 0, sizeof(SignInFrame)));
        if (!frame) reset();
        return frame != nullptr;
    }
    [[nodiscard]] bool open(std::uint64_t token) {
        reset();
        if (!token) return false;
        wchar_t name[64]{};
        previewName(token, name);
        mapping.reset(OpenFileMappingW(FILE_MAP_WRITE, FALSE, name));
        if (!mapping) return false;
        frame = static_cast<SignInFrame*>(MapViewOfFile(mapping.value, FILE_MAP_WRITE, 0, 0, sizeof(SignInFrame)));
        return frame != nullptr;
    }
};

}
