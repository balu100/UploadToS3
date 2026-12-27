#define PACKAGE_BUILD
#include "UploadToS3.cpp"

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) return 1;
    const fs::path dir(argv[1]);
    CreatePackageAssets(dir / L"package");
    const auto result = PackIdentityPackage(FindWindowsKitTool(L"makeappx.exe"),
        dir / L"package", dir / L"identity.msix", dir);
    if (result.exitCode) fwprintf(stderr, L"%ls", result.output.c_str());
    return static_cast<int>(result.exitCode);
}
