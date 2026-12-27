#pragma once

namespace TransferView
{
using namespace Gdiplus;
constexpr int width = 556, height = 326;
constexpr ARGB white = 0xfff3f8ff, muted = 0xffa6bbce, mint = 0xff64edd4;

struct Runtime
{
    ULONG_PTR token{};
    Runtime() { GdiplusStartupInput input; GdiplusStartup(&token, &input, nullptr); }
    ~Runtime() { if (token) GdiplusShutdown(token); }
};

bool Create(HWND window, UploadWindowState& s)
{
    static Runtime runtime;
    if (!runtime.token) return false;
    EnableDarkTitleBar(window);
    DWORD acrylic = 3;
    // Native GDI controls write zero alpha. Keep them outside the glass frame.
    MARGINS frame{0,0,86,0};
    s.glass = SUCCEEDED(DwmSetWindowAttribute(window, 38, &acrylic, sizeof(acrylic))) &&
        SUCCEEDED(DwmExtendFrameIntoClientArea(window, &frame));
    auto style = GetWindowLongPtrW(window, GWL_STYLE) | WS_CLIPCHILDREN;
    SetWindowLongPtrW(window, GWL_STYLE, style);
    RECT bounds{0,0,width,height};
    AdjustWindowRectEx(&bounds, static_cast<DWORD>(style), FALSE, static_cast<DWORD>(GetWindowLongPtrW(window,GWL_EXSTYLE)));
    SetWindowPos(window, nullptr, 0, 0, bounds.right-bounds.left, bounds.bottom-bounds.top,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    s.details = CreateWindowExW(0,L"EDIT",L"",WS_CHILD|ES_MULTILINE|ES_READONLY|WS_VSCROLL|WS_TABSTOP,
        38,139,480,92,window,nullptr,GetModuleHandleW(nullptr),nullptr);
    SetWindowTheme(s.details, L"DarkMode_Explorer", nullptr);
    auto button = [&](int id, PCWSTR caption, int x, int w, bool visible) {
        HWND child = CreateWindowExW(0,L"BUTTON",caption,WS_CHILD|WS_TABSTOP|BS_OWNERDRAW|(visible ? WS_VISIBLE : 0),
            x,273,w,36,window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),GetModuleHandleW(nullptr),nullptr);
        HRGN mask = CreateRoundRectRgn(0,0,w+1,37,16,16);
        if (!SetWindowRgn(child,mask,FALSE)) DeleteObject(mask);
        return child;
    };
    s.buttonOpenLog = button(kOpenLogButtonId,L"Open Log",26,106,true);
    s.buttonCopyLinks = button(kCopyLinksButtonId,L"Copy Links",152,114,false);
    s.retryButton = button(kRetryButtonId,L"Retry Failed",276,128,false);
    s.buttonCancel = button(kCancelButtonId,L"Cancel",414,116,true);
    static HFONT font = CreateFontW(-15,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Segoe UI");
    for (HWND child = GetWindow(window,GW_CHILD); child; child = GetWindow(child,GW_HWNDNEXT))
        SendMessageW(child,WM_SETFONT,reinterpret_cast<WPARAM>(font),FALSE);
    SetTimer(window,1,50,nullptr);
    SetFocus(s.buttonCancel);
    return s.details && s.buttonOpenLog && s.buttonCopyLinks && s.retryButton && s.buttonCancel;
}

BOOL Button(const DRAWITEMSTRUCT& item)
{
    bool accent = item.CtlID == kRetryButtonId || (item.CtlID == kCopyLinksButtonId &&
        !(GetWindowLongPtrW(GetDlgItem(GetParent(item.hwndItem),kRetryButtonId),GWL_STYLE)&WS_VISIBLE));
    bool down = item.itemState & ODS_SELECTED;
    HDC dc = item.hDC;
    RECT rect = item.rcItem;
    SetDCBrushColor(dc,accent ? (down ? RGB(64,195,179) : RGB(100,237,212)) :
        down ? RGB(52,73,93) : RGB(36,51,69));
    FillRect(dc,&rect,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetBkMode(dc,TRANSPARENT);
    SetTextColor(dc,accent ? RGB(11,38,43) : (item.itemState & ODS_DISABLED) ? RGB(140,160,176) : kPrimaryTextColor);
    wchar_t text[64]{};
    GetWindowTextW(item.hwndItem,text,64);
    DrawTextW(dc,text,-1,&rect,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
    if ((item.itemState & (ODS_FOCUS|ODS_NOFOCUSRECT)) == ODS_FOCUS)
    {
        InflateRect(&rect,-5,-5);
        DrawFocusRect(dc,&rect);
    }
    return TRUE;
}

void Round(Graphics& g, Brush& brush, int x, int y, int w, int h, int diameter)
{
    GraphicsPath path;
    path.AddArc(x,y,diameter,diameter,180,90);
    path.AddArc(x+w-diameter,y,diameter,diameter,270,90);
    path.AddArc(x+w-diameter,y+h-diameter,diameter,diameter,0,90);
    path.AddArc(x,y+h-diameter,diameter,diameter,90,90);
    path.CloseFigure();
    g.FillPath(&brush,&path);
}

void Draw(Graphics& g, const UploadWindowState& s, bool glass)
{
    g.Clear(Color(0xff101926));
    if (glass)
    {
        g.SetCompositingMode(CompositingModeSourceCopy);
        LinearGradientBrush base(Point(0,0),Point(0,87),Color(0x00101926),Color(0xff101926));
        g.FillRectangle(&base,0,0,width,86);
        g.SetCompositingMode(CompositingModeSourceOver);
    }
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    LinearGradientBrush sky(Point(0,0),Point(width,0),Color(glass?0xda17253f:0xff17253f),Color(glass?0xce103437:0xff103437));
    g.FillRectangle(&sky,0,0,width,height);
    LinearGradientBrush shade(Point(0,0),Point(0,height),Color(0x00101926),Color(0xef090e1b));
    g.FillRectangle(&shade,0,0,width,height);
    auto text = [&](const std::wstring& str,int x,int y,int w,int size,ARGB color,bool bold=false,
                    StringAlignment align=StringAlignmentNear,int h=0,PCWSTR face=L"Segoe UI") {
        Font font(face,static_cast<REAL>(size),bold ? FontStyleBold : FontStyleRegular,UnitPixel);
        SolidBrush ink(color);
        StringFormat format;
        format.SetAlignment(align);
        format.SetFormatFlags(h ? 0 : StringFormatFlagsNoWrap);
        format.SetTrimming(StringTrimmingEllipsisPath);
        g.DrawString(str.c_str(),-1,&font,RectF(REAL(x),REAL(y),REAL(w),REAL(h?h:size+12)),&format,&ink);
    };
    bool done = s.result != nullptr;
    bool stopped = done && (s.result->cancelled || !s.result->error.empty());
    ARGB accent = stopped ? 0xffffb38c : mint;
    SolidBrush tile(stopped?0x29ff9668:0x2264edd4), track(0x24b1ceed), line(0x22b1ceed);
    Round(g,tile,26,25,52,52,28);
    text(stopped?L"\ue7ba":done?L"\ue73e":L"\ue898",26,38,52,25,accent,false,StringAlignmentCenter,0,L"Segoe Fluent Icons");
    text(done ? (stopped ? L"ATTENTION" : L"COMPLETED") : s.cancelRequested ? L"CANCELING" :
        s.current.starts_with(L"Preparing") ? L"PREPARING" : L"UPLOADING",93,24,280,12,accent,true);
    text(s.current.starts_with(L"Uploading: ") ? s.current.substr(11) : s.current,91,44,done?434:332,21,white,true);
    if (done)
    {
        const auto& r = *s.result;
        text(std::to_wstring(r.uploaded.size())+L" of "+std::to_wstring(r.planned)+L" uploaded   /   "+
            std::to_wstring(r.skipped)+L" skipped",26,94,222,14,muted);
        text(s.status,239,94,291,14,accent,false,StringAlignmentFar);
        SolidBrush panel(0xff101926);
        Round(g,panel,26,126,504,116,22);
    }
    else
    {
        auto bar = [&](int y,int h,int percent) {
            Round(g,track,26,y,504,h,h);
            LinearGradientBrush fill(Point(26,y),Point(531,y),Color(0xff629cff),Color(mint));
            if (percent < 0)
            {
                int t = int(GetTickCount64()%3200);
                Round(g,fill,26+std::min(t,3200-t)/4,y,104,h,h);
            }
            else if (percent) Round(g,fill,26,y,std::max(h,504*percent/100),h,h);
        };
        if (s.filePercent >= 0)
            text(std::to_wstring(s.filePercent)+L"%",415,27,118,36,mint,true,StringAlignmentFar);
        bar(95,9,s.filePercent);
        std::wstring file, elapsed;
        if (s.status.starts_with(L"File ") && s.status.find(L'|') != std::wstring::npos)
        {
            std::wstring bytes, speed=L"\u2013", eta=L"\u2013";
            std::wistringstream fields(s.status);
            std::wstring field;
            while (std::getline(fields,field,L'|'))
            {
                field = Trim(field);
                if (field.starts_with(L"File ")) file = field;
                else if (field.starts_with(L"Elapsed ") || field.starts_with(L"elapsed ")) elapsed = L"Elapsed "+field.substr(8);
                else if (field.starts_with(L"ETA ")) eta = field.substr(4);
                else if (field.ends_with(L"/s")) speed = field;
                else bytes = field.substr(0,field.find_first_of(L"\r\n"));
            }
            auto metric = [&](int x,int w,PCWSTR name,const std::wstring& value) {
                text(name,x,124,w,13,muted);
                text(value,x,146,w,17,white,true);
            };
            metric(25,206,bytes.find(L" / ") == std::wstring::npos ? L"File size" : L"Transferred",bytes);
            metric(255,136,L"Speed",speed);
            metric(414,118,L"Remaining",eta);
            for (int x : {236,395}) g.FillRectangle(&line,x,129,1,38);
        }
        else text(s.status,26,122,504,15,white,false,StringAlignmentNear,65);
        text(file.empty()?L"Overall":L"Overall    /    "+file,25,199,258,14,muted);
        text(elapsed,280,199,184,14,muted,false,StringAlignmentFar);
        text(std::to_wstring(s.overall)+L"%",464,199,68,14,white,true,StringAlignmentFar);
        bar(229,5,s.overall);
    }
    g.FillRectangle(&line,0,255,width,1);
}

// Keep the premultiplied alpha channel intact for the DWM backdrop.
void Paint(HDC dc, const UploadWindowState& state, bool glass)
{
    BITMAPINFO info{};
    auto& header = info.bmiHeader;
    header.biSize = sizeof(header);
    header.biWidth = width;
    header.biHeight = -height;
    header.biPlanes = 1;
    header.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP image = CreateDIBSection(dc,&info,DIB_RGB_COLORS,&bits,nullptr,0);
    if (!image) return;
    {
        Bitmap surface(width,height,width*4,PixelFormat32bppPARGB,static_cast<BYTE*>(bits));
        Graphics graphics(&surface);
        Draw(graphics,state,glass);
    }
    HDC buffer = CreateCompatibleDC(dc);
    auto old = SelectObject(buffer,image);
    BitBlt(dc,0,0,width,height,buffer,0,0,SRCCOPY);
    SelectObject(buffer,old);
    DeleteDC(buffer);
    DeleteObject(image);
}
}
