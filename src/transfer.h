// Included inside the uploader's private namespace.
using TransferEnv = std::map<std::wstring, std::wstring, CaseInsensitiveLess>;

TransferEnv TransferEnvironment(const AppConfig& config)
{
    auto vars = config.protectedKeys;
    vars[L"AWS_REGION"] = config.region;
    if (!config.protectedKeys.empty() && !vars.count(L"AWS_SESSION_TOKEN")) vars[L"AWS_SESSION_TOKEN"] = L"";
    return vars;
}

TransferEnv ParseProfile(const std::wstring& text)
{
    std::wistringstream lines(text);
    std::wstring line;
    TransferEnv values;
    bool profile = false;
    while (std::getline(lines, line))
    {
        line = Trim(line);
        if (line.empty() || line[0] == L'#' || line[0] == L';') continue;
        if (line == L"[default]" && !profile) { profile = true; continue; }
        auto pos = line.find(L'=');
        auto name = Trim(line.substr(0,pos));
        std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c){ return towupper(c); });
        if (!profile || pos == std::wstring::npos || values.count(name) ||
            (name != L"AWS_ACCESS_KEY_ID" && name != L"AWS_SECRET_ACCESS_KEY" && name != L"AWS_SESSION_TOKEN"))
            throw MakeError(L"Only a single default AWS credential profile can be migrated.");
        values[name] = Trim(line.substr(pos+1));
    }
    if (values[L"AWS_ACCESS_KEY_ID"].empty() || values[L"AWS_SECRET_ACCESS_KEY"].empty())
        throw MakeError(L"Incomplete credential profile.");
    return values;
}

void ReadProtectedProfile(AppConfig& config)
{
    auto bytes = ReadTextFile(config.credentialsPath.wstring() + L".dpapi");
    auto data = DecodeBase64(WideToUtf8(bytes));
    DATA_BLOB input{static_cast<DWORD>(data.size()), data.data()}, output{};
    if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output))
        throw MakeError(L"Cannot decrypt credentials with this Windows account.");
    std::string plain(reinterpret_cast<char*>(output.pbData), output.cbData);
    SecureZeroMemory(output.pbData, output.cbData);
    LocalFree(output.pbData);
    config.protectedKeys = ParseProfile(Utf8OrAnsiToWide(plain));
    SecureZeroMemory(plain.data(), plain.size());
}

void ProtectProfile(const fs::path& path)
{
    const auto dest = path.wstring() + L".dpapi";
    if (fs::exists(dest)) throw MakeError(L"Protected profile already exists.");
    auto original = ReadTextFile(path);
    auto values = ParseProfile(original);
    auto raw = WideToUtf8(original);
    DATA_BLOB input{static_cast<DWORD>(raw.size()),reinterpret_cast<BYTE*>(raw.data())}, output{};
    if (!CryptProtectData(&input,L"UploadToS3",nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&output))
        throw MakeError(L"Windows DPAPI encryption failed.");
    DWORD size = 0;
    const auto flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    CryptBinaryToStringW(output.pbData,output.cbData,flags,nullptr,&size);
    std::wstring encoded(size,L'\0');
    bool ok = CryptBinaryToStringW(output.pbData,output.cbData,flags,encoded.data(),&size) != FALSE;
    LocalFree(output.pbData);
    if (!ok) throw MakeError(L"Cannot encode protected profile.");
    encoded.resize(size);
    AppConfig test;
    test.credentialsPath = path;
    WriteUtf8File(dest,encoded);
    ReadProtectedProfile(test);
    if (test.protectedKeys != values || ReadTextFile(path) != original)
        throw MakeError(L"Verification failed. The original profile was preserved.");
    fs::remove(path);
}

bool UseResume(const AppConfig& c, uintmax_t bytes)
{
    return c.resume && bytes >= c.resumeThreshold && c.overwrite == L"replace";
}

bool UseBatch(const AppConfig& c, size_t count)
{
    return c.batch && count >= 8 && c.overwrite == L"replace";
}

std::vector<std::wstring> TransferArguments(const AppConfig& c, const std::wstring& operation)
{
    return {operation, c.endpointUrl, c.region, c.bucket,
        c.protectedKeys.empty() ? c.credentialsPath.wstring() : L"env",
        DataDirectory().wstring(), c.acl, c.verify ? L"1" : L"0"};
}

std::vector<std::wstring> S5Arguments(const AppConfig& config)
{
    std::vector<std::wstring> args;
    if (config.protectedKeys.empty()) args = { L"--credentials-file", config.credentialsPath.wstring() };
    args.insert(args.end(), { L"--endpoint-url", config.endpointUrl });
    return args;
}
