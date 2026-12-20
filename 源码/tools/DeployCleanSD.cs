using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Media;
using System.Net;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Web.Script.Serialization;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Documents;
using System.Windows.Interop;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using Microsoft.Win32;

namespace DeployCleanSD
{
    internal static class NativeMethods
    {
        [DllImport("dwmapi.dll")]
        internal static extern int DwmSetWindowAttribute(IntPtr hwnd, int attr, ref int attrValue, int attrSize);

        internal const int DWMWA_USE_IMMERSIVE_DARK_MODE = 20;
        internal const int WM_DEVICECHANGE = 0x0219;

        internal static void ApplyDarkTitleBar(Window win)
        {
            try
            {
                IntPtr hwnd = new WindowInteropHelper(win).Handle;
                if (hwnd != IntPtr.Zero)
                {
                    int dark = 1;
                    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, ref dark, sizeof(int));
                }
            }
            catch { }
        }
    }

    internal static class LuminolAbi
    {
        internal const uint S5DK_MAGIC = 0x4B443553u; // "S5DK"
        internal const uint S5P3_MAGIC = 0x33503553u; // "S5P3"
        internal const uint EXPECTED_ABI_MAJOR = 3u;

        internal static bool TryReadCoreHeader(string s5dkPath, out uint abiMajor, out uint crc32, out string detail)
        {
            abiMajor = 0u;
            crc32 = 0u;
            detail = "未检测到 S5_DK.BIN（非 Luminol 卡或尚未安装核心）";
            if (!File.Exists(s5dkPath)) return false;

            try
            {
                byte[] hdr = new byte[32];
                using (var fs = new FileStream(s5dkPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
                {
                    if (fs.Read(hdr, 0, hdr.Length) < 28)
                    {
                        detail = "S5_DK.BIN 文件损坏（头部不足 28 字节）";
                        return false;
                    }
                }
                uint magic = BitConverter.ToUInt32(hdr, 0);
                uint major = BitConverter.ToUInt32(hdr, 4);
                uint crc = BitConverter.ToUInt32(hdr, 24);
                if (magic != S5DK_MAGIC)
                {
                    detail = string.Format("S5_DK.BIN 魔数异常 (0x{0:X8})", magic);
                    return false;
                }
                abiMajor = major;
                crc32 = crc;
                detail = string.Format("检测到 Luminol 核心 · ABI v{0}", major);
                return true;
            }
            catch (Exception ex)
            {
                detail = "无法读取 S5_DK.BIN: " + ex.Message;
                return false;
            }
        }

        internal static bool TryReadCoreBytesCrc(byte[] data, out uint abiMajor, out uint crc32)
        {
            abiMajor = 0u;
            crc32 = 0u;
            if (data == null || data.Length < 32) return false;
            if (BitConverter.ToUInt32(data, 0) != S5DK_MAGIC) return false;
            abiMajor = BitConverter.ToUInt32(data, 4);
            crc32 = BitConverter.ToUInt32(data, 24);
            return true;
        }

        internal static bool TryReadPluginHeader(byte[] data, out uint abiMajor, out uint crc32)
        {
            abiMajor = EXPECTED_ABI_MAJOR;
            crc32 = 0u;
            if (data == null || data.Length < 32) return false;
            if (BitConverter.ToUInt32(data, 0) != S5P3_MAGIC) return false;
            abiMajor = BitConverter.ToUInt32(data, 4);
            crc32 = BitConverter.ToUInt32(data, 24);
            return true;
        }

        internal static bool TryReadPluginFileHeader(string path, out uint abiMajor, out uint crc32)
        {
            abiMajor = 0u;
            crc32 = 0u;
            if (!File.Exists(path)) return false;
            try
            {
                byte[] hdr = new byte[32];
                using (var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
                {
                    if (fs.Read(hdr, 0, hdr.Length) < 28) return false;
                }
                return TryReadPluginHeader(hdr, out abiMajor, out crc32);
            }
            catch { return false; }
        }

        // 解析内嵌于 .rodata 中的 "S5VER1:<id>:<major>.<minor>.<patch>"
        internal static Version TryExtractEmbeddedVersion(byte[] data, string expectedId)
        {
            if (data == null || data.Length < 16) return null;
            string prefix = "S5VER1:" + expectedId + ":";
            byte[] pat = Encoding.ASCII.GetBytes(prefix);
            for (int i = 0; i <= data.Length - pat.Length; i++)
            {
                bool match = true;
                for (int j = 0; j < pat.Length; j++)
                {
                    if (data[i + j] != pat[j]) { match = false; break; }
                }
                if (!match) continue;
                int start = i + pat.Length;
                int end = start;
                while (end < data.Length && end - start < 24)
                {
                    byte b = data[end];
                    if ((b >= (byte)'0' && b <= (byte)'9') || b == (byte)'.') end++;
                    else break;
                }
                if (end > start)
                {
                    string verStr = Encoding.ASCII.GetString(data, start, end - start);
                    Version v;
                    if (Version.TryParse(verStr, out v)) return v;
                }
            }
            return null;
        }

        internal static Version TryExtractFileVersion(string path, string expectedId)
        {
            if (!File.Exists(path)) return null;
            try { return TryExtractEmbeddedVersion(File.ReadAllBytes(path), expectedId); }
            catch { return null; }
        }
    }

    internal sealed class ReleaseInfo
    {
        public string TagName { get; set; }
        public Version ParsedVersion { get; set; }
        public string HtmlUrl { get; set; }
        public string ExeDownloadUrl { get; set; }
        public string Body { get; set; }
    }

    internal static class UpdateChecker
    {
        internal const string APP_VERSION_STR = "1.7.3";
        internal static readonly Version AppVersion = new Version(APP_VERSION_STR);
        internal const string REPO_URL = "https://github.com/kongbai9420/lumix-s5-luminol-tools";
        internal const string RELEASES_PAGE = "https://github.com/kongbai9420/lumix-s5-luminol-tools/releases";
        internal const string LATEST_API = "https://api.github.com/repos/kongbai9420/lumix-s5-luminol-tools/releases/latest";

        private static string UnescapeJson(string s)
        {
            if (string.IsNullOrEmpty(s)) return "";
            return s.Replace("\\r\\n", "\n")
                    .Replace("\\n", "\n")
                    .Replace("\\r", "\n")
                    .Replace("\\t", "  ")
                    .Replace("\\\"", "\"")
                    .Replace("\\\\", "\\");
        }

        private static string ExtractJsonString(string json, string key)
        {
            var m = Regex.Match(json, "\"" + Regex.Escape(key) + "\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
            return m.Success ? UnescapeJson(m.Groups[1].Value) : "";
        }

        internal static ReleaseInfo FetchLatest(out string errMsg)
        {
            errMsg = null;
            try
            {
                ServicePointManager.SecurityProtocol = (SecurityProtocolType)3072 | SecurityProtocolType.Tls12;
                var req = (HttpWebRequest)WebRequest.Create(LATEST_API);
                req.Method = "GET";
                req.UserAgent = "LUMIX-S5-Luminol-Tools/" + APP_VERSION_STR;
                req.Accept = "application/vnd.github+json";
                req.Timeout = 8000;
                req.ReadWriteTimeout = 8000;
                req.Proxy = WebRequest.GetSystemWebProxy();

                using (var resp = (HttpWebResponse)req.GetResponse())
                using (var sr = new StreamReader(resp.GetResponseStream(), Encoding.UTF8))
                {
                    string json = sr.ReadToEnd();
                    string tag = ExtractJsonString(json, "tag_name");
                    string htmlUrl = ExtractJsonString(json, "html_url");
                    string body = ExtractJsonString(json, "body");

                    if (string.IsNullOrWhiteSpace(tag))
                    {
                        errMsg = "未解析到有效版本号";
                        return null;
                    }

                    string cleanTag = tag.Trim().TrimStart('v', 'V');
                    int dash = cleanTag.IndexOf('-');
                    if (dash > 0) cleanTag = cleanTag.Substring(0, dash);
                    Version parsed;
                    if (!Version.TryParse(cleanTag, out parsed))
                    {
                        errMsg = "无法解析版本号: " + tag;
                        return null;
                    }

                    // 查找 .exe 附件下载链接
                    string exeUrl = "";
                    var matches = Regex.Matches(json, "\"browser_download_url\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
                    foreach (Match mm in matches)
                    {
                        string u = UnescapeJson(mm.Groups[1].Value);
                        if (u.EndsWith(".exe", StringComparison.OrdinalIgnoreCase))
                        {
                            exeUrl = u;
                            break;
                        }
                    }

                    return new ReleaseInfo
                    {
                        TagName = tag,
                        ParsedVersion = parsed,
                        HtmlUrl = string.IsNullOrEmpty(htmlUrl) ? RELEASES_PAGE : htmlUrl,
                        ExeDownloadUrl = exeUrl,
                        Body = body
                    };
                }
            }
            catch (WebException wex)
            {
                var hresp = wex.Response as HttpWebResponse;
                if (hresp != null && hresp.StatusCode == HttpStatusCode.NotFound)
                    errMsg = "仓库尚未发布任何 Release";
                else
                    errMsg = "网络请求失败：" + wex.Message;
                return null;
            }
            catch (Exception ex)
            {
                errMsg = "检查更新异常：" + ex.Message;
                return null;
            }
        }
    }

    internal static class WavImporter
    {
        private static bool IsFat83Char(char c)
        {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        }

        internal static bool IsValid83Stem(string stem)
        {
            if (string.IsNullOrEmpty(stem) || stem.Length > 8) return false;
            foreach (char c in stem)
                if (!IsFat83Char(c)) return false;
            return true;
        }

        /// <summary>
        /// 规范化相机屏幕显示名：将 α/Ⅱ/Ⅲ/全角括号等常见相机型号特殊字符转为安全字符，
        /// 过滤 Emoji 及字库不支持的生僻符号，并按 UTF-8 ≤ 30 字节安全截断（不切半个汉字）。
        /// </summary>
        internal static string SanitizeCameraTitle(string raw)
        {
            if (string.IsNullOrWhiteSpace(raw)) return "音效";
            string s = raw
                .Replace("α", "A").Replace("Α", "A")
                .Replace("Ⅰ", "I").Replace("Ⅱ", "II").Replace("Ⅲ", "III").Replace("Ⅳ", "IV").Replace("Ⅴ", "V")
                .Replace("×", "x").Replace("·", "-").Replace("•", "-").Replace("—", "-").Replace("–", "-").Replace("～", "-").Replace("~", "-")
                .Replace("【", "[").Replace("】", "]").Replace("「", "[").Replace("」", "]").Replace("『", "[").Replace("』", "]")
                .Replace("（", "(").Replace("）", ")").Replace("：", ":").Replace("，", ",").Replace("、", "/")
                .Replace("=", "-").Replace("\r", " ").Replace("\n", " ");

            var sb = new StringBuilder(s.Length);
            bool prevSpace = false;
            foreach (char c in s)
            {
                if (char.IsSurrogate(c) || char.IsControl(c)) continue;
                bool okAscii = (c >= 0x20 && c <= 0x7E);
                bool okCjk = (c >= 0x4E00 && c <= 0x9FFF);
                if (!okAscii && !okCjk) continue;
                if (c == ' ')
                {
                    if (sb.Length == 0 || prevSpace) continue;
                    prevSpace = true;
                }
                else
                {
                    prevSpace = false;
                }
                sb.Append(c);
            }

            string clean = sb.ToString().Trim();
            if (clean.Length == 0) return "音效";

            // 按 UTF-8 <= 30 字节截断，适配机内 SFX_LIB_TITLE_MAX=32 且不截断多字节汉字
            char[] chars = clean.ToCharArray();
            int bytes = 0;
            int cutLen = 0;
            for (int i = 0; i < chars.Length; i++)
            {
                int cb = Encoding.UTF8.GetByteCount(chars, i, 1);
                if (bytes + cb > 30) break;
                bytes += cb;
                cutLen = i + 1;
            }
            return cutLen > 0 ? clean.Substring(0, cutLen).TrimEnd() : "音效";
        }

        // 读取任意常见 WAV（8/16/24/32-bit PCM 或 32-bit IEEE Float，单/多声道），统一规范化为 16-bit PCM 单声道（≤ 2.95s）
        internal static byte[] ConvertToSafe16BitMonoWav(string srcPath, out bool trimmed, out string err)
        {
            trimmed = false;
            err = null;
            byte[] raw;
            try { raw = File.ReadAllBytes(srcPath); }
            catch (Exception ex) { err = "无法读取文件: " + ex.Message; return null; }
            return ConvertToSafe16BitMonoWavBytes(raw, out trimmed, out err);
        }

        internal static byte[] ConvertToSafe16BitMonoWavBytes(byte[] raw, out bool trimmed, out string err)
        {
            trimmed = false;
            err = null;
            if (raw == null || raw.Length < 44 ||
                raw[0] != 'R' || raw[1] != 'I' || raw[2] != 'F' || raw[3] != 'F' ||
                raw[8] != 'W' || raw[9] != 'A' || raw[10] != 'V' || raw[11] != 'E')
            {
                err = "不是有效的 RIFF WAV 文件（请先转为 .wav）";
                return null;
            }

            ushort audioFmt = 0, channels = 0, bitsPerSample = 0;
            uint sampleRate = 0;
            int dataOff = -1, dataLen = 0;

            int pos = 12;
            while (pos + 8 <= raw.Length)
            {
                string id = Encoding.ASCII.GetString(raw, pos, 4);
                int chunkSize = BitConverter.ToInt32(raw, pos + 4);
                pos += 8;
                if (chunkSize < 0 || pos + chunkSize > raw.Length)
                    chunkSize = Math.Max(0, raw.Length - pos);

                if (id == "fmt " && chunkSize >= 16)
                {
                    audioFmt = BitConverter.ToUInt16(raw, pos);
                    channels = BitConverter.ToUInt16(raw, pos + 2);
                    sampleRate = BitConverter.ToUInt32(raw, pos + 4);
                    bitsPerSample = BitConverter.ToUInt16(raw, pos + 14);
                    if (audioFmt == 0xFFFE && chunkSize >= 40)
                    {
                        ushort subFmt = BitConverter.ToUInt16(raw, pos + 24);
                        audioFmt = subFmt;
                    }
                }
                else if (id == "data")
                {
                    dataOff = pos;
                    dataLen = chunkSize;
                }

                pos += chunkSize + (chunkSize & 1);
            }

            if (dataOff < 0 || dataLen <= 0 || channels == 0 || sampleRate < 8000 || sampleRate > 192000)
            {
                err = "WAV 头部参数无效或无音频数据";
                return null;
            }

            if (!((audioFmt == 1 && (bitsPerSample == 8 || bitsPerSample == 16 || bitsPerSample == 24 || bitsPerSample == 32)) ||
                  (audioFmt == 3 && bitsPerSample == 32)))
            {
                err = string.Format("不支持的 WAV 编码（fmt={0}, {1}-bit）", audioFmt, bitsPerSample);
                return null;
            }

            int bytesPerSample = bitsPerSample / 8;
            int frameBytes = bytesPerSample * channels;
            int totalFrames = dataLen / frameBytes;
            if (totalFrames <= 0)
            {
                err = "WAV 音频为空";
                return null;
            }

            int maxFrames = (int)(sampleRate * 295L / 100L); // 2.95s 上限，留足余量防 3.0s 拒读
            if (totalFrames > maxFrames)
            {
                totalFrames = maxFrames;
                trimmed = true;
            }

            int outDataBytes = totalFrames * 2;
            byte[] outWav = new byte[44 + outDataBytes];

            // RIFF WAVE 16-bit PCM Mono header
            Encoding.ASCII.GetBytes("RIFF").CopyTo(outWav, 0);
            BitConverter.GetBytes(36 + outDataBytes).CopyTo(outWav, 4);
            Encoding.ASCII.GetBytes("WAVE").CopyTo(outWav, 8);
            Encoding.ASCII.GetBytes("fmt ").CopyTo(outWav, 12);
            BitConverter.GetBytes(16).CopyTo(outWav, 16);
            BitConverter.GetBytes((ushort)1).CopyTo(outWav, 20);
            BitConverter.GetBytes((ushort)1).CopyTo(outWav, 22);
            BitConverter.GetBytes(sampleRate).CopyTo(outWav, 24);
            BitConverter.GetBytes(sampleRate * 2u).CopyTo(outWav, 28);
            BitConverter.GetBytes((ushort)2).CopyTo(outWav, 32);
            BitConverter.GetBytes((ushort)16).CopyTo(outWav, 34);
            Encoding.ASCII.GetBytes("data").CopyTo(outWav, 36);
            BitConverter.GetBytes(outDataBytes).CopyTo(outWav, 40);

            int outPos = 44;
            for (int f = 0; f < totalFrames; f++)
            {
                int fOff = dataOff + f * frameBytes;
                double acc = 0.0;
                for (int c = 0; c < channels; c++)
                {
                    int sOff = fOff + c * bytesPerSample;
                    double v = 0.0;
                    if (audioFmt == 1 && bitsPerSample == 8)
                    {
                        v = (raw[sOff] - 128) / 128.0;
                    }
                    else if (audioFmt == 1 && bitsPerSample == 16)
                    {
                        v = BitConverter.ToInt16(raw, sOff) / 32768.0;
                    }
                    else if (audioFmt == 1 && bitsPerSample == 24)
                    {
                        int s24 = raw[sOff] | (raw[sOff + 1] << 8) | ((sbyte)raw[sOff + 2] << 16);
                        v = s24 / 8388608.0;
                    }
                    else if (audioFmt == 1 && bitsPerSample == 32)
                    {
                        v = BitConverter.ToInt32(raw, sOff) / 2147483648.0;
                    }
                    else if (audioFmt == 3 && bitsPerSample == 32)
                    {
                        v = BitConverter.ToSingle(raw, sOff);
                    }
                    acc += v;
                }
                double mono = acc / channels;
                if (mono > 1.0) mono = 1.0;
                if (mono < -1.0) mono = -1.0;
                short s16 = (short)Math.Round(mono * 32767.0);
                outWav[outPos++] = (byte)(s16 & 0xFF);
                outWav[outPos++] = (byte)((s16 >> 8) & 0xFF);
            }
            return outWav;
        }
    }

    internal static class RefPhotoPacker
    {
        private const uint MAGIC_REF_IDX = 0x31464552u; // "REF1"
        private const uint MAGIC_REF_PAK = 0x314B5052u; // "RPK1"
        private const int TARGET_AREA = 102400; // ~1/6 of 960x640
        private const int MAX_DIM = 360;
        private const int MAX_REFS = 256;

        internal sealed class RefEntry
        {
            public ushort Width;
            public ushort Height;
            public string Title;
            public byte[] Rgb565BottomUp;
        }

        private static void FitSixthArea(int w, int h, out int nw, out int nh)
        {
            double scale = Math.Sqrt((double)TARGET_AREA / Math.Max(1.0, (double)w * (double)h));
            nw = Math.Max(64, (int)Math.Round(w * scale));
            nh = Math.Max(64, (int)Math.Round(h * scale));
            if (nw > MAX_DIM)
            {
                nh = Math.Max(64, (int)Math.Round((double)nh * MAX_DIM / nw));
                nw = MAX_DIM;
            }
            if (nh > MAX_DIM)
            {
                nw = Math.Max(64, (int)Math.Round((double)nw * MAX_DIM / nh));
                nh = MAX_DIM;
            }
            nw &= ~1;
            nh &= ~1;
            if (nw < 64) nw = 64;
            if (nh < 64) nh = 64;
        }

        private static BitmapSource ApplyExifOrientation(BitmapFrame frame)
        {
            try
            {
                var meta = frame.Metadata as BitmapMetadata;
                if (meta != null && meta.ContainsQuery("System.Photo.Orientation"))
                {
                    object o = meta.GetQuery("System.Photo.Orientation");
                    if (o != null)
                    {
                        ushort orient = Convert.ToUInt16(o);
                        double angle = 0;
                        if (orient == 6) angle = 90;
                        else if (orient == 3) angle = 180;
                        else if (orient == 8) angle = 270;
                        if (angle != 0)
                            return new TransformedBitmap(frame, new RotateTransform(angle));
                    }
                }
            }
            catch { }
            return frame;
        }

        internal static RefEntry ConvertImageFile(string path, out string err)
        {
            err = null;
            try
            {
                byte[] raw = File.ReadAllBytes(path);
                using (var ms = new MemoryStream(raw))
                {
                    var decoder = BitmapDecoder.Create(ms, BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad);
                    if (decoder.Frames.Count == 0) { err = "无效图片文件"; return null; }
                    BitmapSource src = ApplyExifOrientation(decoder.Frames[0]);
                    int sw = src.PixelWidth;
                    int sh = src.PixelHeight;
                    if (sw <= 0 || sh <= 0) { err = "图片尺寸无效"; return null; }

                    int nw, nh;
                    FitSixthArea(sw, sh, out nw, out nh);

                    // High-quality resize via WPF DrawingVisual -> RenderTargetBitmap
                    var dv = new DrawingVisual();
                    using (var dc = dv.RenderOpen())
                    {
                        RenderOptions.SetBitmapScalingMode(dv, BitmapScalingMode.HighQuality);
                        dc.DrawImage(src, new Rect(0, 0, nw, nh));
                    }
                    var rtb = new RenderTargetBitmap(nw, nh, 96, 96, PixelFormats.Pbgra32);
                    rtb.Render(dv);
                    var bgr = new FormatConvertedBitmap(rtb, PixelFormats.Bgr32, null, 0);

                    int stride = nw * 4;
                    byte[] px = new byte[stride * nh];
                    bgr.CopyPixels(px, stride, 0);

                    // Encode bottom-up RGB565 little-endian (1:1 identical to pack_refs.py)
                    byte[] out565 = new byte[nw * nh * 2];
                    int dst = 0;
                    for (int y = nh - 1; y >= 0; y--)
                    {
                        int row = y * stride;
                        for (int x = 0; x < nw; x++)
                        {
                            int o = row + x * 4;
                            byte b = px[o];
                            byte g = px[o + 1];
                            byte r = px[o + 2];
                            ushort v = (ushort)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
                            out565[dst++] = (byte)(v & 0xFF);
                            out565[dst++] = (byte)((v >> 8) & 0xFF);
                        }
                    }

                    string stem = Path.GetFileNameWithoutExtension(path).Trim();
                    string title = WavImporter.SanitizeCameraTitle(stem);
                    if (title.Length > 31) title = title.Substring(0, 31);

                    return new RefEntry
                    {
                        Width = (ushort)nw,
                        Height = (ushort)nh,
                        Title = title,
                        Rgb565BottomUp = out565
                    };
                }
            }
            catch (Exception ex)
            {
                err = ex.Message;
                return null;
            }
        }

        internal static List<RefEntry> LoadExisting(string refsDir)
        {
            var list = new List<RefEntry>();
            string idxPath = Path.Combine(refsDir, "INDEX.BIN");
            string pakPath = Path.Combine(refsDir, "REFS.PAK");
            if (!File.Exists(idxPath) || !File.Exists(pakPath)) return list;
            try
            {
                byte[] idx = File.ReadAllBytes(idxPath);
                byte[] pak = File.ReadAllBytes(pakPath);
                if (idx.Length < 32 || pak.Length < 8) return list;
                if (BitConverter.ToUInt32(idx, 0) != MAGIC_REF_IDX || BitConverter.ToUInt32(pak, 0) != MAGIC_REF_PAK)
                    return list;
                ushort n = BitConverter.ToUInt16(idx, 6);
                if (n > MAX_REFS) n = MAX_REFS;
                for (int i = 0; i < n; i++)
                {
                    int off = 32 + i * 76;
                    if (off + 76 > idx.Length) break;
                    ushort w = BitConverter.ToUInt16(idx, off);
                    ushort h = BitConverter.ToUInt16(idx, off + 2);
                    uint roff = BitConverter.ToUInt32(idx, off + 4);
                    uint rlen = BitConverter.ToUInt32(idx, off + 8);
                    if (roff + rlen > (uint)pak.Length || w == 0 || h == 0) continue;
                    string title = Encoding.Unicode.GetString(idx, off + 12, 64).TrimEnd('\0');
                    byte[] blob = new byte[rlen];
                    Buffer.BlockCopy(pak, (int)roff, blob, 0, (int)rlen);
                    list.Add(new RefEntry { Width = w, Height = h, Title = title, Rgb565BottomUp = blob });
                }
            }
            catch { }
            return list;
        }

        internal static void SavePack(string refsDir, List<RefEntry> entries)
        {
            Directory.CreateDirectory(refsDir);
            int count = Math.Min(entries.Count, MAX_REFS);
            using (var pakMs = new MemoryStream())
            using (var idxMs = new MemoryStream())
            using (var pakBw = new BinaryWriter(pakMs))
            using (var idxBw = new BinaryWriter(idxMs))
            {
                pakBw.Write(MAGIC_REF_PAK);
                pakBw.Write((uint)count);

                idxBw.Write(MAGIC_REF_IDX);
                idxBw.Write((ushort)1);
                idxBw.Write((ushort)count);
                idxBw.Write((ushort)0);
                idxBw.Write(new byte[22]);

                for (int i = 0; i < count; i++)
                {
                    var e = entries[i];
                    uint offset = (uint)pakMs.Position;
                    uint length = (uint)e.Rgb565BottomUp.Length;
                    pakBw.Write(e.Rgb565BottomUp);

                    idxBw.Write(e.Width);
                    idxBw.Write(e.Height);
                    idxBw.Write(offset);
                    idxBw.Write(length);

                    byte[] nameBuf = new byte[64];
                    string t = e.Title ?? "";
                    if (t.Length > 31) t = t.Substring(0, 31);
                    byte[] u16 = Encoding.Unicode.GetBytes(t);
                    Buffer.BlockCopy(u16, 0, nameBuf, 0, Math.Min(62, u16.Length));
                    idxBw.Write(nameBuf);
                }

                File.WriteAllBytes(Path.Combine(refsDir, "REFS.PAK"), pakMs.ToArray());
                File.WriteAllBytes(Path.Combine(refsDir, "INDEX.BIN"), idxMs.ToArray());
            }
        }
    }

    internal static class PosePackHelper
    {
        private const uint MAGIC_POS1 = 0x31534F50u; // "POS1"
        private const uint MAGIC_REF1 = 0x31464552u; // "REF1"
        private const long MAX_SCAN_ZIP_BYTES = 100L * 1024L * 1024L;

        internal sealed class PosePackInfo
        {
            public bool IsZip;
            public string SourcePath;
            public ushort NumCats;
            public ushort NumPoses;
            public int PakCount;
            public bool HasDemoRefs;
        }

        private static bool IsCatPakName(string fileName)
        {
            if (string.IsNullOrEmpty(fileName)) return false;
            if (fileName.IndexOf('/') >= 0 || fileName.IndexOf('\\') >= 0 || fileName.Contains("..")) return false;
            string up = fileName.ToUpperInvariant();
            if (!up.StartsWith("CAT", StringComparison.Ordinal) || !up.EndsWith(".PAK", StringComparison.Ordinal))
                return false;
            if (up.Length < 8 || up.Length > 12) return false;
            for (int i = 3; i < up.Length - 4; i++)
            {
                char c = up[i];
                if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '_'))
                    return false;
            }
            return true;
        }

        private static string NormalizeZipDir(string fullName)
        {
            if (string.IsNullOrEmpty(fullName)) return "";
            string norm = fullName.Replace('\\', '/');
            int slash = norm.LastIndexOf('/');
            return (slash >= 0) ? norm.Substring(0, slash + 1) : "";
        }

        private static string ZipEntryFileName(string fullName)
        {
            if (string.IsNullOrEmpty(fullName)) return "";
            string norm = fullName.Replace('\\', '/');
            int slash = norm.LastIndexOf('/');
            return (slash >= 0) ? norm.Substring(slash + 1) : norm;
        }

        private static byte[] ReadEntryBytes(ZipArchiveEntry entry, int maxBytes)
        {
            using (var s = entry.Open())
            using (var ms = new MemoryStream())
            {
                byte[] buf = new byte[4096];
                int total = 0;
                while (total < maxBytes)
                {
                    int want = Math.Min(buf.Length, maxBytes - total);
                    int n = s.Read(buf, 0, want);
                    if (n <= 0) break;
                    ms.Write(buf, 0, n);
                    total += n;
                }
                return ms.ToArray();
            }
        }

        private static bool TryParsePos1Header(byte[] hdr, out ushort numCats, out ushort numPoses)
        {
            numCats = 0;
            numPoses = 0;
            if (hdr == null || hdr.Length < 32) return false;
            uint magic = BitConverter.ToUInt32(hdr, 0);
            ushort ver = BitConverter.ToUInt16(hdr, 4);
            ushort w = BitConverter.ToUInt16(hdr, 6);
            ushort h = BitConverter.ToUInt16(hdr, 8);
            ushort nc = BitConverter.ToUInt16(hdr, 10);
            ushort np = BitConverter.ToUInt16(hdr, 12);
            if (magic != MAGIC_POS1 || ver != 1 || w != 360 || h != 480 || nc == 0 || nc > 32 || np == 0 || np > 1024)
                return false;
            numCats = nc;
            numPoses = np;
            return true;
        }

        private static bool IsRef1Header(byte[] hdr)
        {
            return hdr != null && hdr.Length >= 32 &&
                   BitConverter.ToUInt32(hdr, 0) == MAGIC_REF1 &&
                   BitConverter.ToUInt16(hdr, 4) == 1 &&
                   BitConverter.ToUInt16(hdr, 6) > 0;
        }

        internal static bool TryInspectZip(string zipPath, out PosePackInfo info, out string err)
        {
            info = null;
            err = null;
            if (string.IsNullOrEmpty(zipPath) || !File.Exists(zipPath))
            {
                err = "ZIP 文件不存在";
                return false;
            }
            try
            {
                using (var zf = ZipFile.OpenRead(zipPath))
                {
                    ZipArchiveEntry posIdxEntry = null;
                    string posPrefix = null;
                    ushort numCats = 0, numPoses = 0;

                    foreach (var e in zf.Entries)
                    {
                        string fn = ZipEntryFileName(e.FullName);
                        if (!fn.Equals("INDEX.BIN", StringComparison.OrdinalIgnoreCase)) continue;
                        byte[] hdr = ReadEntryBytes(e, 32);
                        if (TryParsePos1Header(hdr, out numCats, out numPoses))
                        {
                            posIdxEntry = e;
                            posPrefix = NormalizeZipDir(e.FullName);
                            break;
                        }
                    }

                    if (posIdxEntry == null)
                    {
                        err = "压缩包内未找到有效的动作库 INDEX.BIN（POS1 格式）";
                        return false;
                    }

                    int pakCnt = 0;
                    foreach (var e in zf.Entries)
                    {
                        if (!NormalizeZipDir(e.FullName).Equals(posPrefix, StringComparison.OrdinalIgnoreCase))
                            continue;
                        if (IsCatPakName(ZipEntryFileName(e.FullName)))
                            pakCnt++;
                    }
                    if (pakCnt == 0)
                    {
                        err = "压缩包内缺少 CAT*.PAK 动作数据包";
                        return false;
                    }

                    bool hasRefs = false;
                    foreach (var e in zf.Entries)
                    {
                        if (!ZipEntryFileName(e.FullName).Equals("INDEX.BIN", StringComparison.OrdinalIgnoreCase))
                            continue;
                        string rPrefix = NormalizeZipDir(e.FullName);
                        if (rPrefix.Equals(posPrefix, StringComparison.OrdinalIgnoreCase))
                            continue;
                        byte[] hdr = ReadEntryBytes(e, 32);
                        if (!IsRef1Header(hdr)) continue;
                        bool hasRefPak = zf.Entries.Any(p =>
                            NormalizeZipDir(p.FullName).Equals(rPrefix, StringComparison.OrdinalIgnoreCase) &&
                            ZipEntryFileName(p.FullName).Equals("REFS.PAK", StringComparison.OrdinalIgnoreCase));
                        if (hasRefPak) { hasRefs = true; break; }
                    }

                    info = new PosePackInfo
                    {
                        IsZip = true,
                        SourcePath = Path.GetFullPath(zipPath),
                        NumCats = numCats,
                        NumPoses = numPoses,
                        PakCount = pakCnt,
                        HasDemoRefs = hasRefs
                    };
                    return true;
                }
            }
            catch (Exception ex)
            {
                err = "无法读取 ZIP 压缩包：" + ex.Message;
                return false;
            }
        }

        private static bool TryInspectExactPoseDir(string dir, out PosePackInfo info)
        {
            info = null;
            if (string.IsNullOrEmpty(dir) || !Directory.Exists(dir)) return false;
            string idxPath = Path.Combine(dir, "INDEX.BIN");
            if (!File.Exists(idxPath)) return false;
            try
            {
                byte[] hdr = new byte[32];
                using (var fs = File.OpenRead(idxPath))
                {
                    if (fs.Read(hdr, 0, 32) < 32) return false;
                }
                ushort numCats, numPoses;
                if (!TryParsePos1Header(hdr, out numCats, out numPoses)) return false;

                int pakCnt = 0;
                foreach (string f in Directory.GetFiles(dir, "CAT*.PAK"))
                {
                    if (IsCatPakName(Path.GetFileName(f))) pakCnt++;
                }
                if (pakCnt == 0) return false;

                string parent = Path.GetDirectoryName(Path.GetFullPath(dir).TrimEnd('\\', '/')) ?? "";
                string siblingRefs = Path.Combine(parent, "REFS");
                bool hasRefs = Directory.Exists(siblingRefs) &&
                               File.Exists(Path.Combine(siblingRefs, "INDEX.BIN")) &&
                               File.Exists(Path.Combine(siblingRefs, "REFS.PAK"));

                info = new PosePackInfo
                {
                    IsZip = false,
                    SourcePath = Path.GetFullPath(dir),
                    NumCats = numCats,
                    NumPoses = numPoses,
                    PakCount = pakCnt,
                    HasDemoRefs = hasRefs
                };
                return true;
            }
            catch
            {
                return false;
            }
        }

        internal static bool TryInspectDirectory(string rootDir, out PosePackInfo info, out string err)
        {
            info = null;
            err = null;
            if (string.IsNullOrEmpty(rootDir) || !Directory.Exists(rootDir))
            {
                err = "目录不存在";
                return false;
            }

            string[] directSubs =
            {
                rootDir,
                Path.Combine(rootDir, "POSES"),
                Path.Combine(rootDir, @"LUMIX\POSES"),
                Path.Combine(rootDir, @"POSE_PACK\LUMIX\POSES")
            };
            foreach (string c in directSubs)
            {
                if (TryInspectExactPoseDir(c, out info)) return true;
            }

            // Also inspect 1-level subdirectories (e.g., extracted wrapper folder -> POSES\)
            try
            {
                foreach (string sub in Directory.GetDirectories(rootDir))
                {
                    if (TryInspectExactPoseDir(sub, out info)) return true;
                    if (TryInspectExactPoseDir(Path.Combine(sub, "POSES"), out info)) return true;
                    if (TryInspectExactPoseDir(Path.Combine(sub, @"LUMIX\POSES"), out info)) return true;
                }
            }
            catch { }

            err = "所选目录（含下级 POSES / LUMIX\\POSES）未找到有效的动作库 INDEX.BIN + CAT*.PAK";
            return false;
        }

        internal static bool TryResolveAnySource(string path, out PosePackInfo info, out string err)
        {
            info = null;
            err = null;
            if (string.IsNullOrEmpty(path))
            {
                err = "路径为空";
                return false;
            }
            if (File.Exists(path))
            {
                if (path.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
                    return TryInspectZip(path, out info, out err);
                string parentDir = Path.GetDirectoryName(path);
                return TryInspectDirectory(parentDir, out info, out err);
            }
            if (Directory.Exists(path))
            {
                if (TryInspectDirectory(path, out info, out err)) return true;
                // Fallback: check if the directory itself directly contains a Pose ZIP
                try
                {
                    foreach (string z in Directory.GetFiles(path, "*.zip"))
                    {
                        var fi = new FileInfo(z);
                        if (fi.Length > 0 && fi.Length <= MAX_SCAN_ZIP_BYTES)
                        {
                            string zerr;
                            if (TryInspectZip(z, out info, out zerr)) return true;
                        }
                    }
                }
                catch { }
                return false;
            }
            err = "文件或目录不存在";
            return false;
        }

        private static PosePackInfo TryFindPoseZipInDir(string dir, bool requireKeyword)
        {
            if (string.IsNullOrEmpty(dir) || !Directory.Exists(dir)) return null;
            try
            {
                var zips = Directory.GetFiles(dir, "*.zip")
                    .OrderByDescending(f =>
                    {
                        string n = Path.GetFileName(f).ToUpperInvariant();
                        int score = 0;
                        if (n.Contains("动作") || n.Contains("POSE")) score += 10;
                        if (n.Contains("LUMIX") || n.Contains("709")) score += 5;
                        return score;
                    })
                    .ThenByDescending(f => File.GetLastWriteTimeUtc(f));

                foreach (string z in zips)
                {
                    string n = Path.GetFileName(z).ToUpperInvariant();
                    if (requireKeyword && !n.Contains("动作") && !n.Contains("POSE"))
                        continue;
                    var fi = new FileInfo(z);
                    if (fi.Length <= 0 || fi.Length > MAX_SCAN_ZIP_BYTES) continue;
                    PosePackInfo info;
                    string err;
                    if (TryInspectZip(z, out info, out err))
                        return info;
                }
            }
            catch { }
            return null;
        }

        internal static PosePackInfo FindDefaultSource()
        {
            string exeDir = AppDomain.CurrentDomain.BaseDirectory;

            // 1. Prefer portable Pose ZIP placed right alongside the toolbox exe (or in 构建产物\)
            PosePackInfo found = TryFindPoseZipInDir(exeDir, false);
            if (found != null) return found;

            string[] dirCands =
            {
                Path.Combine(exeDir, "POSES"),
                Path.Combine(exeDir, @"LUMIX\POSES"),
                Path.Combine(exeDir, @"..\POSES"),
                Path.Combine(exeDir, @"..\构建产物\POSES"),
                Path.Combine(exeDir, @"..\..\松下s5m2\sd-assets\POSE_PACK\LUMIX\POSES"),
                @"c:\AI\相机开发\松下s5m2\sd-assets\POSE_PACK\LUMIX\POSES"
            };
            // Also check parent 构建产物\ for a Pose ZIP before falling back to dev folder
            try
            {
                string buildDir = Path.GetFullPath(Path.Combine(exeDir, @"..\构建产物"));
                if (!buildDir.Equals(Path.GetFullPath(exeDir).TrimEnd('\\'), StringComparison.OrdinalIgnoreCase))
                {
                    found = TryFindPoseZipInDir(buildDir, true);
                    if (found != null) return found;
                }
            }
            catch { }

            foreach (string c in dirCands)
            {
                try
                {
                    string full = Path.GetFullPath(c);
                    PosePackInfo info;
                    if (TryInspectExactPoseDir(full, out info))
                        return info;
                }
                catch { }
            }

            // 2. Check user's Downloads & Desktop for downloaded Pose ZIP archives
            string userProfile = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
            if (!string.IsNullOrEmpty(userProfile))
            {
                found = TryFindPoseZipInDir(Path.Combine(userProfile, "Downloads"), true);
                if (found != null) return found;
            }
            string desktop = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
            if (!string.IsNullOrEmpty(desktop))
            {
                found = TryFindPoseZipInDir(desktop, true);
                if (found != null) return found;
            }

            return null;
        }

        private static long CopyZipEntryToFile(ZipArchiveEntry entry, string dstPath)
        {
            using (var src = entry.Open())
            using (var dst = File.Create(dstPath))
            {
                src.CopyTo(dst);
                return dst.Length;
            }
        }

        internal static void InstallToSd(PosePackInfo src, string sdRoot,
            out long totalBytes, out int pakCnt, out bool copiedDemoRefs)
        {
            totalBytes = 0;
            pakCnt = 0;
            copiedDemoRefs = false;

            string dstPoseDir = Path.Combine(sdRoot, "POSES");
            string dstRefDir = Path.Combine(sdRoot, "REFS");
            Directory.CreateDirectory(dstPoseDir);

            if (src.IsZip)
            {
                using (var zf = ZipFile.OpenRead(src.SourcePath))
                {
                    ZipArchiveEntry posIdx = null;
                    string posPrefix = null;
                    ushort nc, np;
                    foreach (var e in zf.Entries)
                    {
                        if (!ZipEntryFileName(e.FullName).Equals("INDEX.BIN", StringComparison.OrdinalIgnoreCase))
                            continue;
                        if (TryParsePos1Header(ReadEntryBytes(e, 32), out nc, out np))
                        {
                            posIdx = e;
                            posPrefix = NormalizeZipDir(e.FullName);
                            break;
                        }
                    }
                    if (posIdx == null)
                        throw new InvalidOperationException("ZIP 内缺少有效的 POS1 INDEX.BIN");

                    totalBytes += CopyZipEntryToFile(posIdx, Path.Combine(dstPoseDir, "INDEX.BIN"));

                    foreach (var e in zf.Entries)
                    {
                        if (!NormalizeZipDir(e.FullName).Equals(posPrefix, StringComparison.OrdinalIgnoreCase))
                            continue;
                        string fn = ZipEntryFileName(e.FullName);
                        if (!IsCatPakName(fn)) continue;
                        string dstPak = Path.Combine(dstPoseDir, fn.ToUpperInvariant());
                        totalBytes += CopyZipEntryToFile(e, dstPak);
                        pakCnt++;
                    }
                    if (pakCnt == 0)
                        throw new InvalidOperationException("ZIP 内未解压出任何 CAT*.PAK 动作包");

                    // Optional demo REFS inside the same ZIP (only if SD card doesn't already have REFS\INDEX.BIN)
                    if (!File.Exists(Path.Combine(dstRefDir, "INDEX.BIN")))
                    {
                        ZipArchiveEntry refIdx = null;
                        string refPrefix = null;
                        foreach (var e in zf.Entries)
                        {
                            if (!ZipEntryFileName(e.FullName).Equals("INDEX.BIN", StringComparison.OrdinalIgnoreCase))
                                continue;
                            string rp = NormalizeZipDir(e.FullName);
                            if (rp.Equals(posPrefix, StringComparison.OrdinalIgnoreCase)) continue;
                            if (IsRef1Header(ReadEntryBytes(e, 32)))
                            {
                                refIdx = e;
                                refPrefix = rp;
                                break;
                            }
                        }
                        if (refIdx != null)
                        {
                            ZipArchiveEntry refPak = zf.Entries.FirstOrDefault(p =>
                                NormalizeZipDir(p.FullName).Equals(refPrefix, StringComparison.OrdinalIgnoreCase) &&
                                ZipEntryFileName(p.FullName).Equals("REFS.PAK", StringComparison.OrdinalIgnoreCase));
                            if (refPak != null)
                            {
                                Directory.CreateDirectory(dstRefDir);
                                CopyZipEntryToFile(refIdx, Path.Combine(dstRefDir, "INDEX.BIN"));
                                CopyZipEntryToFile(refPak, Path.Combine(dstRefDir, "REFS.PAK"));
                                copiedDemoRefs = true;
                            }
                        }
                    }
                }
            }
            else
            {
                string idxSrc = Path.Combine(src.SourcePath, "INDEX.BIN");
                File.Copy(idxSrc, Path.Combine(dstPoseDir, "INDEX.BIN"), true);
                totalBytes += new FileInfo(idxSrc).Length;

                foreach (string pak in Directory.GetFiles(src.SourcePath, "CAT*.PAK"))
                {
                    string fn = Path.GetFileName(pak);
                    if (!IsCatPakName(fn)) continue;
                    string dstPak = Path.Combine(dstPoseDir, fn.ToUpperInvariant());
                    File.Copy(pak, dstPak, true);
                    totalBytes += new FileInfo(pak).Length;
                    pakCnt++;
                }

                string parent = Path.GetDirectoryName(src.SourcePath.TrimEnd('\\', '/')) ?? "";
                string siblingRefs = Path.Combine(parent, "REFS");
                if (Directory.Exists(siblingRefs) &&
                    File.Exists(Path.Combine(siblingRefs, "INDEX.BIN")) &&
                    File.Exists(Path.Combine(siblingRefs, "REFS.PAK")) &&
                    !File.Exists(Path.Combine(dstRefDir, "INDEX.BIN")))
                {
                    Directory.CreateDirectory(dstRefDir);
                    File.Copy(Path.Combine(siblingRefs, "INDEX.BIN"), Path.Combine(dstRefDir, "INDEX.BIN"), true);
                    File.Copy(Path.Combine(siblingRefs, "REFS.PAK"), Path.Combine(dstRefDir, "REFS.PAK"), true);
                    copiedDemoRefs = true;
                }
            }
        }
    }

    public sealed class OnlineSoundItem : INotifyPropertyChanged
    {
        private bool _isChecked;
        private string _playBtnText = "试听";

        public string Id { get; set; }
        public string Title { get; set; }
        public string Category { get; set; }
        public string Author { get; set; }
        public string Attribution { get; set; }
        public double DurationSec { get; set; }
        public string PreviewUrl { get; set; }
        public byte[] CachedWav { get; set; }

        public string DurationText { get { return string.Format("{0:F2}s", DurationSec); } }
        public string MetaLine
        {
            get
            {
                string a = string.IsNullOrWhiteSpace(Author) ? "社区作者" : Author;
                string attr = string.IsNullOrWhiteSpace(Attribution) ? "" : ("  ·  " + Attribution.Replace("\r", " ").Replace("\n", " ").Trim());
                return "作者：" + a + attr;
            }
        }

        public bool IsChecked
        {
            get { return _isChecked; }
            set { if (_isChecked != value) { _isChecked = value; OnPropertyChanged("IsChecked"); } }
        }

        public string PlayBtnText
        {
            get { return _playBtnText; }
            set { if (_playBtnText != value) { _playBtnText = value; OnPropertyChanged("PlayBtnText"); } }
        }

        public event PropertyChangedEventHandler PropertyChanged;
        private void OnPropertyChanged(string name)
        {
            var h = PropertyChanged;
            if (h != null) h(this, new PropertyChangedEventArgs(name));
        }
    }

    internal static class OnlineSoundApi
    {
        internal const string BASE_URL = "https://sony.leonardsaikou.top";
        internal const string SOUNDS_PAGE_URL = "https://sony.leonardsaikou.top/sounds";

        private static string DictStr(IDictionary<string, object> d, string key)
        {
            object v;
            return (d != null && d.TryGetValue(key, out v) && v != null) ? v.ToString() : "";
        }

        private static double DictDbl(IDictionary<string, object> d, string key)
        {
            object v;
            if (d == null || !d.TryGetValue(key, out v) || v == null) return 0.0;
            double r;
            return double.TryParse(v.ToString(), out r) ? r : 0.0;
        }

        internal static List<OnlineSoundItem> FetchAllSounds(out string err)
        {
            err = null;
            var list = new List<OnlineSoundItem>();
            try
            {
                ServicePointManager.SecurityProtocol = (SecurityProtocolType)3072 | SecurityProtocolType.Tls12;
                var ser = new JavaScriptSerializer { MaxJsonLength = 8 * 1024 * 1024 };

                for (int page = 1; page <= 10; page++)
                {
                    string url = string.Format("{0}/api/sounds?page={1}&limit=50", BASE_URL, page);
                    var req = (HttpWebRequest)WebRequest.Create(url);
                    req.Method = "GET";
                    req.UserAgent = "LUMIX-S5-Luminol-Tools/" + UpdateChecker.APP_VERSION_STR;
                    req.Timeout = 12000;
                    req.ReadWriteTimeout = 12000;
                    req.Proxy = WebRequest.GetSystemWebProxy();

                    string json;
                    using (var resp = (HttpWebResponse)req.GetResponse())
                    using (var sr = new StreamReader(resp.GetResponseStream(), Encoding.UTF8))
                    {
                        json = sr.ReadToEnd();
                    }

                    var root = ser.DeserializeObject(json) as IDictionary<string, object>;
                    if (root == null) break;
                    var posts = root.ContainsKey("posts") ? root["posts"] as object[] : null;
                    if (posts == null || posts.Length == 0) break;

                    foreach (object po in posts)
                    {
                        var post = po as IDictionary<string, object>;
                        if (post == null) continue;
                        var assets = post.ContainsKey("assets") ? post["assets"] as object[] : null;
                        if (assets == null) continue;

                        string previewUrl = "";
                        double dur = 0.0;
                        foreach (object ao in assets)
                        {
                            var a = ao as IDictionary<string, object>;
                            if (a == null) continue;
                            string kind = DictStr(a, "kind");
                            string u = DictStr(a, "url");
                            if (kind == "audio_preview" && !string.IsNullOrEmpty(u))
                            {
                                previewUrl = u.StartsWith("http", StringComparison.OrdinalIgnoreCase) ? u : (BASE_URL + u);
                                dur = DictDbl(a, "duration");
                                break;
                            }
                        }
                        if (string.IsNullOrEmpty(previewUrl)) continue;

                        string author = DictStr(post, "display_name");
                        if (string.IsNullOrWhiteSpace(author)) author = DictStr(post, "username");

                        list.Add(new OnlineSoundItem
                        {
                            Id = DictStr(post, "id"),
                            Title = DictStr(post, "title").Trim(),
                            Category = DictStr(post, "category").Trim(),
                            Author = author.Trim(),
                            Attribution = DictStr(post, "attribution").Trim(),
                            DurationSec = dur,
                            PreviewUrl = previewUrl
                        });
                    }

                    object hasMoreObj;
                    bool hasMore = root.TryGetValue("has_more", out hasMoreObj) && hasMoreObj is bool && (bool)hasMoreObj;
                    if (!hasMore) break;
                }
            }
            catch (Exception ex)
            {
                err = "拉取在线音效库失败：" + ex.Message;
                return null;
            }
            return list;
        }

        internal static byte[] DownloadWav(string url)
        {
            ServicePointManager.SecurityProtocol = (SecurityProtocolType)3072 | SecurityProtocolType.Tls12;
            using (var wc = new WebClient())
            {
                wc.Proxy = WebRequest.GetSystemWebProxy();
                wc.Headers.Add("User-Agent", "LUMIX-S5-Luminol-Tools/" + UpdateChecker.APP_VERSION_STR);
                return wc.DownloadData(url);
            }
        }
    }

    public sealed class DriveItemViewModel
    {
        public string RootPath { get; set; }
        public string DriveBadge { get; set; }
        public string TitleLine { get; set; }
        public string CoreDetail { get; set; }
        public string StatusPillText { get; set; }
        public Brush DriveBg { get; set; }
        public Brush DriveFg { get; set; }
        public Brush DetailFg { get; set; }
        public Brush PillBg { get; set; }
        public Brush PillBorder { get; set; }
        public Brush PillFg { get; set; }

        public bool HasS5Dk { get; set; }
        public bool HasS5DkBak { get; set; }
        public bool CoreHeaderValid { get; set; }
        public uint CoreAbiMajor { get; set; }
        public uint CoreCrc32 { get; set; }
        public Version CoreL1Ver { get; set; }
        public bool HasL1FocusCore { get; set; }
        public int CoreSeries { get; set; } // 0=未知, 1=S5助手3.0.1~3.2.2, 2=S5助手3.5.0
        public string CoreSeriesLabel { get; set; }
        public bool IsUnknownStockCore { get; set; }
        public long CoreFileSize { get; set; }

        public bool CleanSdFileExists { get; set; }
        public bool CleanSdInList { get; set; }
        public uint CleanSdCrc32 { get; set; }
        public Version CleanSdVer { get; set; }

        public bool MenuKeyFileExists { get; set; }
        public bool MenuKeyInList { get; set; }
        public uint MenuKeyCrc32 { get; set; }
        public Version MenuKeyVer { get; set; }

        public bool SfxFileExists { get; set; }
        public bool SfxBakExists { get; set; }
        public bool SfxInList { get; set; }
        public uint SfxCrc32 { get; set; }
        public Version SfxVer { get; set; }

        public bool Lut512FileExists { get; set; }
        public bool Lut512BakExists { get; set; }
        public bool Lut512InList { get; set; }
        public uint Lut512Crc32 { get; set; }
        public Version Lut512Ver { get; set; }

        public bool PoseFileExists { get; set; }
        public bool PoseInList { get; set; }
        public uint PoseCrc32 { get; set; }
        public Version PoseVer { get; set; }
        public bool HasPosePack { get; set; }
        public bool HasRefPack { get; set; }

        public bool IsCompatible { get; set; }
        public bool IsAbiMismatch { get; set; }
    }

    internal static class AppBrushes
    {
        internal static Brush Hex(string h)
        {
            var b = new SolidColorBrush((Color)ColorConverter.ConvertFromString(h));
            b.Freeze();
            return b;
        }

        internal static readonly Brush TextPrimary = Hex("#F0F3F7");
        internal static readonly Brush TextMuted = Hex("#8B95A5");
        internal static readonly Brush Amber = Hex("#F0AD14");
        internal static readonly Brush Green = Hex("#34D399");
        internal static readonly Brush Red = Hex("#F87171");

        internal static readonly Brush GreenBg = Hex("#122B22");
        internal static readonly Brush GreenBorder = Hex("#1E5440");
        internal static readonly Brush AmberBg = Hex("#2B2110");
        internal static readonly Brush AmberBorder = Hex("#634916");
        internal static readonly Brush RedBg = Hex("#2E1519");
        internal static readonly Brush RedBorder = Hex("#6B262E");
        internal static readonly Brush NeutralBg = Hex("#232A35");
        internal static readonly Brush NeutralBorder = Hex("#364050");
    }

    internal sealed class DeployApp
    {
        private const string MainWindowXaml = @"
<Window xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation'
        xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'
        Title='LUMIX S5 Luminol 增强插件工具箱'
        Width='810' Height='980'
        MinWidth='760' MinHeight='780'
        ResizeMode='CanResize'
        WindowStartupLocation='CenterScreen'
        Background='#0E1116'
        Foreground='#F0F3F7'
        FontFamily='Microsoft YaHei UI, Segoe UI'
        UseLayoutRounding='True'
        SnapsToDevicePixels='True'
        TextOptions.TextFormattingMode='Ideal'
        TextOptions.TextRenderingMode='ClearType'>
    <Window.Resources>
        <Style x:Key='PrimaryBtn' TargetType='Button'>
            <Setter Property='Background' Value='#F0AD14'/>
            <Setter Property='Foreground' Value='#111418'/>
            <Setter Property='FontSize' Value='14'/>
            <Setter Property='FontWeight' Value='Bold'/>
            <Setter Property='Height' Value='44'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='BorderThickness' Value='0'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' CornerRadius='9' Padding='16,0'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#F7BC31'/>
                            </Trigger>
                            <Trigger Property='IsPressed' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#D4960D'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Background' Value='#252B35'/>
                                <Setter Property='Foreground' Value='#646F80'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style x:Key='SecondaryBtn' TargetType='Button'>
            <Setter Property='Background' Value='#1C222C'/>
            <Setter Property='Foreground' Value='#E2E7EF'/>
            <Setter Property='FontSize' Value='13'/>
            <Setter Property='FontWeight' Value='SemiBold'/>
            <Setter Property='Height' Value='44'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='BorderBrush' Value='#313A48'/>
            <Setter Property='BorderThickness' Value='1'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}'
                                BorderBrush='{TemplateBinding BorderBrush}'
                                BorderThickness='{TemplateBinding BorderThickness}'
                                CornerRadius='9' Padding='14,0'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#262E3B'/>
                                <Setter TargetName='bd' Property='BorderBrush' Value='#485468'/>
                            </Trigger>
                            <Trigger Property='IsPressed' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#171C24'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Background' Value='#161B22'/>
                                <Setter TargetName='bd' Property='BorderBrush' Value='#232933'/>
                                <Setter Property='Foreground' Value='#555F6E'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style x:Key='SmallBtn' TargetType='Button' BasedOn='{StaticResource SecondaryBtn}'>
            <Setter Property='Height' Value='28'/>
            <Setter Property='FontSize' Value='12'/>
            <Setter Property='FontWeight' Value='Normal'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}'
                                BorderBrush='{TemplateBinding BorderBrush}'
                                BorderThickness='1' CornerRadius='7' Padding='11,0'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#27303E'/>
                                <Setter TargetName='bd' Property='BorderBrush' Value='#4A576B'/>
                            </Trigger>
                            <Trigger Property='IsPressed' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#161B22'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Opacity' Value='0.45'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style x:Key='OptionCheckBox' TargetType='CheckBox'>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='HorizontalContentAlignment' Value='Stretch'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='CheckBox'>
                        <Border x:Name='card' Background='#1A2029' BorderBrush='#293240' BorderThickness='1'
                                CornerRadius='9' Padding='12,9'>
                            <DockPanel>
                                <Border x:Name='box' DockPanel.Dock='Left' Width='18' Height='18' CornerRadius='5'
                                        Background='#11151C' BorderBrush='#485468' BorderThickness='1.5'
                                        VerticalAlignment='Center' Margin='0,0,12,0'>
                                    <Path x:Name='chk' Data='M 3,9 L 7,13 L 14,4' Stroke='#111418' StrokeThickness='2.2'
                                          StrokeStartLineCap='Round' StrokeEndLineCap='Round' StrokeLineJoin='Round'
                                          Visibility='Collapsed'/>
                                </Border>
                                <ContentPresenter VerticalAlignment='Center'/>
                            </DockPanel>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='card' Property='Background' Value='#202733'/>
                                <Setter TargetName='card' Property='BorderBrush' Value='#3D495C'/>
                            </Trigger>
                            <Trigger Property='IsChecked' Value='True'>
                                <Setter TargetName='card' Property='Background' Value='#1E242E'/>
                                <Setter TargetName='card' Property='BorderBrush' Value='#B88614'/>
                                <Setter TargetName='box' Property='Background' Value='#F0AD14'/>
                                <Setter TargetName='box' Property='BorderBrush' Value='#F0AD14'/>
                                <Setter TargetName='chk' Property='Visibility' Value='Visible'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='card' Property='Opacity' Value='0.5'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style x:Key='DriveListItem' TargetType='ListBoxItem'>
            <Setter Property='Background' Value='Transparent'/>
            <Setter Property='Padding' Value='0'/>
            <Setter Property='Margin' Value='0,0,0,6'/>
            <Setter Property='HorizontalContentAlignment' Value='Stretch'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='ListBoxItem'>
                        <Border x:Name='card' Background='#1A2029' BorderBrush='#293240' BorderThickness='1'
                                CornerRadius='9' Padding='11,8'>
                            <ContentPresenter/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='card' Property='Background' Value='#202733'/>
                                <Setter TargetName='card' Property='BorderBrush' Value='#3D495C'/>
                            </Trigger>
                            <Trigger Property='IsSelected' Value='True'>
                                <Setter TargetName='card' Property='Background' Value='#222833'/>
                                <Setter TargetName='card' Property='BorderBrush' Value='#F0AD14'/>
                                <Setter TargetName='card' Property='BorderThickness' Value='1.5'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style TargetType='ScrollBar'>
            <Setter Property='Width' Value='7'/>
            <Setter Property='Background' Value='Transparent'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='ScrollBar'>
                        <Grid Background='Transparent'>
                            <Track x:Name='PART_Track' IsDirectionReversed='True'>
                                <Track.Thumb>
                                    <Thumb>
                                        <Thumb.Template>
                                            <ControlTemplate TargetType='Thumb'>
                                                <Border Background='#343E4E' CornerRadius='3.5' Margin='1'/>
                                            </ControlTemplate>
                                        </Thumb.Template>
                                    </Thumb>
                                </Track.Thumb>
                            </Track>
                        </Grid>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
    </Window.Resources>

    <Grid Margin='24,16,24,12'>
        <Grid.RowDefinitions>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='*'/>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='118'/>
            <RowDefinition Height='Auto'/>
        </Grid.RowDefinitions>

        <!-- 顶部标题栏 -->
        <DockPanel Grid.Row='0' Margin='0,0,0,12'>
            <StackPanel DockPanel.Dock='Right' Orientation='Horizontal' VerticalAlignment='Top' Margin='12,2,0,0'>
                <Border x:Name='PluginBadgeBorder' Background='#122B22' BorderBrush='#1E5440' BorderThickness='1'
                        CornerRadius='13' Padding='11,3.5' Margin='0,0,8,0' VerticalAlignment='Center'>
                    <TextBlock x:Name='TxtPluginBadge' Text='ABI v3 · 4/4 模块就绪' Foreground='#34D399'
                               FontSize='11.5' FontWeight='SemiBold' VerticalAlignment='Center'/>
                </Border>
                <Button x:Name='BtnCheckUpdate' Style='{StaticResource SmallBtn}' Content='检查更新' Margin='0,0,6,0'/>
                <Button x:Name='BtnAbout' Style='{StaticResource SmallBtn}' Content='关于与声明'/>
            </StackPanel>

            <StackPanel>
                <StackPanel Orientation='Horizontal' Margin='0,0,0,4'>
                    <Border Background='#2B2110' BorderBrush='#5E4514' BorderThickness='1' CornerRadius='4' Padding='6,1.5' Margin='0,0,8,0'>
                        <TextBlock Text='LUMIX DC-S5 / S5D' Foreground='#F0AD14' FontSize='10.5' FontWeight='Bold'/>
                    </Border>
                    <TextBlock Text='LUMINOL ABI v3.1  ·  BY KONGBAI9420' Foreground='#8B95A5'
                               FontSize='11' FontWeight='SemiBold' VerticalAlignment='Center'/>
                </StackPanel>
                <TextBlock Text='松下 S5 增强插件工具箱' FontSize='21' FontWeight='Bold' Foreground='#F4F7FA'/>
            </StackPanel>
        </DockPanel>

        <!-- 卡片 1：SD 卡检测与 ABI 校验 -->
        <Border Grid.Row='1' Background='#161B22' BorderBrush='#262E3A' BorderThickness='1' CornerRadius='12' Padding='14,12' Margin='0,0,0,10'>
            <Grid>
                <Grid.RowDefinitions>
                    <RowDefinition Height='Auto'/>
                    <RowDefinition Height='84'/>
                    <RowDefinition Height='Auto'/>
                </Grid.RowDefinitions>

                <DockPanel Grid.Row='0' Margin='0,0,0,8'>
                    <StackPanel DockPanel.Dock='Right' Orientation='Horizontal'>
                        <Button x:Name='BtnRefresh' Style='{StaticResource SmallBtn}' Content='刷新' Margin='0,0,6,0'/>
                        <Button x:Name='BtnOpenDir' Style='{StaticResource SmallBtn}' Content='打开目录'/>
                    </StackPanel>
                    <StackPanel Orientation='Horizontal' VerticalAlignment='Center'>
                        <Path Data='M4,2 H14 L18,6 V20 H4 Z M7,5 V9 M10,5 V9 M13,5 V9'
                              Stroke='#F0AD14' StrokeThickness='1.5' Width='16' Height='18' Stretch='Uniform' Margin='0,0,7,0'/>
                        <TextBlock Text='第 1 步：选择相机 SD 卡' FontSize='13.5' FontWeight='Bold' Foreground='#F0F3F7' VerticalAlignment='Center'/>
                        <TextBlock Text='（插卡自动识别，仅显示移动卡，绝不碰电脑硬盘）' FontSize='11.2' Foreground='#7E8999'
                                   Margin='6,0,0,0' VerticalAlignment='Center'/>
                    </StackPanel>
                </DockPanel>

                <Border Grid.Row='1' Background='#10141B' BorderBrush='#222935' BorderThickness='1' CornerRadius='9' Padding='7'>
                    <Grid>
                        <ListBox x:Name='LstDrives' Background='Transparent' BorderThickness='0'
                                 ItemContainerStyle='{StaticResource DriveListItem}'
                                 ScrollViewer.HorizontalScrollBarVisibility='Disabled'>
                            <ListBox.ItemTemplate>
                                <DataTemplate>
                                    <DockPanel>
                                        <Border DockPanel.Dock='Left' Width='38' Height='38' CornerRadius='8'
                                                Background='{Binding DriveBg}' Margin='0,0,10,0'>
                                            <TextBlock Text='{Binding DriveBadge}' Foreground='{Binding DriveFg}'
                                                       FontSize='13.5' FontWeight='Bold'
                                                       HorizontalAlignment='Center' VerticalAlignment='Center'/>
                                        </Border>
                                        <Border DockPanel.Dock='Right' Background='{Binding PillBg}'
                                                BorderBrush='{Binding PillBorder}' BorderThickness='1'
                                                CornerRadius='11' Padding='9,3' VerticalAlignment='Center' Margin='10,0,0,0'>
                                            <TextBlock Text='{Binding StatusPillText}' Foreground='{Binding PillFg}'
                                                       FontSize='11' FontWeight='SemiBold'/>
                                        </Border>
                                        <StackPanel VerticalAlignment='Center'>
                                            <TextBlock Text='{Binding TitleLine}' Foreground='#F0F3F7'
                                                       FontSize='12.5' FontWeight='SemiBold' TextTrimming='CharacterEllipsis'/>
                                            <TextBlock Text='{Binding CoreDetail}' Foreground='{Binding DetailFg}'
                                                       FontSize='11' Margin='0,2,0,0' TextTrimming='CharacterEllipsis'/>
                                        </StackPanel>
                                    </DockPanel>
                                </DataTemplate>
                            </ListBox.ItemTemplate>
                        </ListBox>

                        <StackPanel x:Name='EmptyDrivesPanel' VerticalAlignment='Center' HorizontalAlignment='Center' Visibility='Collapsed'>
                            <TextBlock Text='未检测到已插入的 SD 卡' Foreground='#A5B0C0' FontSize='13' FontWeight='SemiBold' HorizontalAlignment='Center'/>
                            <TextBlock Text='将 SD 卡插入读卡器后会自动识别并检测 Luminol 核心版本' Foreground='#6F7B8C' FontSize='11' Margin='0,3,0,0' HorizontalAlignment='Center'/>
                        </StackPanel>
                    </Grid>
                </Border>

                <TextBlock x:Name='TxtCardStatus' Grid.Row='2' Text='请插入 SD 卡...' Foreground='#8B95A5'
                           FontSize='11.5' Margin='2,7,2,0' TextTrimming='CharacterEllipsis'/>
            </Grid>
        </Border>

        <!-- 卡片 2：六项独立模块自由勾选 -->
        <Border Grid.Row='2' Background='#161B22' BorderBrush='#262E3A' BorderThickness='1' CornerRadius='12' Padding='14,11' Margin='0,0,0,9'>
            <Grid>
                <Grid.RowDefinitions>
                    <RowDefinition Height='Auto'/>
                    <RowDefinition Height='*'/>
                </Grid.RowDefinitions>
                <DockPanel Grid.Row='0' Margin='0,0,0,8'>
                    <StackPanel DockPanel.Dock='Right' Orientation='Horizontal' VerticalAlignment='Center'>
                        <Button x:Name='BtnOnlineAudio' Style='{StaticResource SmallBtn}' Content='在线音效库'
                                Foreground='#F0AD14' BorderBrush='#5E4514' Margin='0,0,5,0'/>
                        <Button x:Name='BtnImportAudio' Style='{StaticResource SmallBtn}' Content='导入音效' Margin='0,0,5,0'/>
                        <Button x:Name='BtnImportPoses' Style='{StaticResource SmallBtn}' Content='写入动作库'
                                ToolTip='自动识别本机/同目录动作库压缩包(.zip)或目录，也支持手动选择 .zip/其他目录，或直接将压缩包/文件夹拖入窗口'
                                Foreground='#34D399' BorderBrush='#1E5440' Margin='0,0,5,0'/>
                        <Button x:Name='BtnImportRefs' Style='{StaticResource SmallBtn}' Content='打包参考照片'
                                Foreground='#38BDF8' BorderBrush='#1E4B63'/>
                    </StackPanel>
                    <TextBlock Text='第 2 步：勾选想要安装或卸载的功能' FontSize='13.5' FontWeight='Bold' Foreground='#F0F3F7' VerticalAlignment='Center'/>
                </DockPanel>

                <ScrollViewer Grid.Row='1' VerticalScrollBarVisibility='Auto' HorizontalScrollBarVisibility='Disabled' Padding='0,0,4,0'>
                    <StackPanel>
                <!-- 选项 1：安全清卡 -->
                <CheckBox x:Name='ChkCleanSd' Style='{StaticResource OptionCheckBox}' IsChecked='True' Margin='0,0,0,6'>
                    <DockPanel>
                        <Border x:Name='PillCleanSd' DockPanel.Dock='Right' Background='#232A35' BorderBrush='#364050' BorderThickness='1'
                                CornerRadius='10' Padding='9,2.5' VerticalAlignment='Center' Margin='10,0,0,0'>
                            <TextBlock x:Name='TxtPillCleanSd' Text='未检测' Foreground='#8B95A5' FontSize='11' FontWeight='SemiBold'/>
                        </Border>
                        <StackPanel>
                            <StackPanel Orientation='Horizontal'>
                                <TextBlock Text='1. 机内安全清卡（不删插件和滤镜）' Foreground='#F0F3F7' FontSize='12.8' FontWeight='Bold'/>
                                <TextBlock x:Name='TxtSizeCleanSd' Text='  (cleansd.s5p · 4.7 KB)' Foreground='#7E8999' FontSize='11' VerticalAlignment='Center'/>
                            </StackPanel>
                            <TextBlock Text='清空照片视频但 100% 保留插件、LUT 滤镜、音效和设置（默认不删加锁照片），再也不怕原厂格式化误删插件。用法：Luminol →「安全清卡」一键清理（通用 3.0.1~3.5.0）。' Foreground='#9BA7B8' FontSize='11' Margin='0,2.5,0,0' TextWrapping='Wrap' LineHeight='15.5'/>
                        </StackPanel>
                    </DockPanel>
                </CheckBox>

                <!-- 选项 2：快捷键唤起 Luminol 菜单 -->
                <CheckBox x:Name='ChkMenuKey' Style='{StaticResource OptionCheckBox}' IsChecked='True' Margin='0,0,0,6'>
                    <DockPanel>
                        <Border x:Name='PillMenuKey' DockPanel.Dock='Right' Background='#232A35' BorderBrush='#364050' BorderThickness='1'
                                CornerRadius='10' Padding='9,2.5' VerticalAlignment='Center' Margin='10,0,0,0'>
                            <TextBlock x:Name='TxtPillMenuKey' Text='未检测' Foreground='#8B95A5' FontSize='11' FontWeight='SemiBold'/>
                        </Border>
                        <StackPanel>
                            <StackPanel Orientation='Horizontal'>
                                <TextBlock Text='2. 快捷键一键打开 Luminol 菜单' Foreground='#F0F3F7' FontSize='12.8' FontWeight='Bold'/>
                                <TextBlock x:Name='TxtSizeMenuKey' Text='  (menukey.s5p · 0.6 KB)' Foreground='#7E8999' FontSize='11' VerticalAlignment='Center'/>
                            </StackPanel>
                            <TextBlock Text='拍照取景界面按一下实体键即可秒开 Luminol，不用每次钻深层设置翻找。用法：进机内「全局设置 → 按键映射」绑定顺手实体键即可（通用 3.0.1~3.5.0）。' Foreground='#9BA7B8' FontSize='11' Margin='0,2.5,0,0' TextWrapping='Wrap' LineHeight='15.5'/>
                        </StackPanel>
                    </DockPanel>
                </CheckBox>

                <!-- 选项 3：增强版音频库提示音插件 -->
                <CheckBox x:Name='ChkSfxLib' Style='{StaticResource OptionCheckBox}' IsChecked='True' Margin='0,0,0,6'>
                    <DockPanel>
                        <Border x:Name='PillSfxLib' DockPanel.Dock='Right' Background='#232A35' BorderBrush='#364050' BorderThickness='1'
                                CornerRadius='10' Padding='9,2.5' VerticalAlignment='Center' Margin='10,0,0,0'>
                            <TextBlock x:Name='TxtPillSfxLib' Text='未检测' Foreground='#8B95A5' FontSize='11' FontWeight='SemiBold'/>
                        </Border>
                        <StackPanel>
                            <StackPanel Orientation='Horizontal'>
                                <TextBlock Text='3. 机内中文音效库（菜单重构 · 告别插电脑刷槽位）' Foreground='#F0F3F7' FontSize='12.8' FontWeight='Bold'/>
                                <TextBlock x:Name='TxtSizeSfxLib' Text='  (sfx.s5p · 12.1 KB)' Foreground='#7E8999' FontSize='11' VerticalAlignment='Center'/>
                            </StackPanel>
                            <TextBlock Text='告别原版“电脑写死槽位、换声必拔卡”！点上方按钮批量导入最多 64 首，机内 00→27 顺序直白命名、中文名先试听再保存、重启自动生效（通用 3.0.1~3.5.0，勿手动直拷 SFX）。' Foreground='#9BA7B8' FontSize='11' Margin='0,2.5,0,0' TextWrapping='Wrap' LineHeight='15.5'/>
                        </StackPanel>
                    </DockPanel>
                </CheckBox>

                <!-- 选项 4：动作线稿与彩色参考照片小窗（重力横竖屏 + 触控选图与拖动） -->
                <CheckBox x:Name='ChkPoseRef' Style='{StaticResource OptionCheckBox}' IsChecked='True' Margin='0,0,0,6'>
                    <DockPanel>
                        <Border x:Name='PillPoseRef' DockPanel.Dock='Right' Background='#232A35' BorderBrush='#364050' BorderThickness='1'
                                CornerRadius='10' Padding='9,2.5' VerticalAlignment='Center' Margin='10,0,0,0'>
                            <TextBlock x:Name='TxtPillPoseRef' Text='未检测' Foreground='#8B95A5' FontSize='11' FontWeight='SemiBold'/>
                        </Border>
                        <StackPanel>
                            <StackPanel Orientation='Horizontal'>
                                <TextBlock Text='4. 取景动作线稿与参考图小窗（重力横竖屏 · 触控选图/拖动）' Foreground='#F0F3F7' FontSize='12.8' FontWeight='Bold'/>
                                <TextBlock x:Name='TxtSizePoseRef' Text='  (pose.s5p · 28.6 KB)' Foreground='#34D399' FontSize='11' VerticalAlignment='Center'/>
                            </StackPanel>
                            <TextBlock Text='取景叠加去底透明动作线稿 + 彩色参考小窗！支持重力感应自动横竖屏、小窗自由触控拖动与 65%/80%/100% 三档缩放、随机 1/2/4 张触屏直点选图、5 视角与半按隐藏（通用 3.0.1~3.5.0）。' Foreground='#9BA7B8' FontSize='11' Margin='0,2.5,0,0' TextWrapping='Wrap' LineHeight='15.5'/>
                        </StackPanel>
                    </DockPanel>
                </CheckBox>

                <!-- 选项 5：左侧栏默认焦点优化（可选替换 S5_DK.BIN） -->
                <CheckBox x:Name='ChkFocusCore' Style='{StaticResource OptionCheckBox}' IsChecked='False' Margin='0,0,0,6'>
                    <DockPanel>
                        <Border x:Name='PillFocusCore' DockPanel.Dock='Right' Background='#232A35' BorderBrush='#364050' BorderThickness='1'
                                CornerRadius='10' Padding='9,2.5' VerticalAlignment='Center' Margin='10,0,0,0'>
                            <TextBlock x:Name='TxtPillFocusCore' Text='未检测' Foreground='#8B95A5' FontSize='11' FontWeight='SemiBold'/>
                        </Border>
                        <StackPanel>
                            <StackPanel Orientation='Horizontal'>
                                <TextBlock Text='5. 菜单交互优化：打开后先选左侧功能栏' Foreground='#F0F3F7' FontSize='12.8' FontWeight='Bold'/>
                                <TextBlock x:Name='TxtSizeCore' Text='  (S5_DK.BIN · 双版自适应)' Foreground='#F0AD14' FontSize='11' VerticalAlignment='Center'/>
                            </StackPanel>
                            <TextBlock Text='原版进 Luminol 会直入 LUT，切插件得先按左键退出；装此项后默认停在左侧栏直接挑插件。内置 3.2.2 与 3.5.0 双核心插卡自动匹配（自动备份 S5_DK.BAK，随时可还原）。' Foreground='#9BA7B8' FontSize='11' Margin='0,2.5,0,0' TextWrapping='Wrap' LineHeight='15.5'/>
                        </StackPanel>
                    </DockPanel>
                </CheckBox>

                <!-- 选项 6：LUT 上限扩容至 512 个（仅适配 S5助手 3.5.0） -->
                <CheckBox x:Name='ChkLut512' Style='{StaticResource OptionCheckBox}' IsChecked='False'>
                    <DockPanel>
                        <Border x:Name='PillLut512' DockPanel.Dock='Right' Background='#232A35' BorderBrush='#364050' BorderThickness='1'
                                CornerRadius='10' Padding='9,2.5' VerticalAlignment='Center' Margin='10,0,0,0'>
                            <TextBlock x:Name='TxtPillLut512' Text='未检测' Foreground='#8B95A5' FontSize='11' FontWeight='SemiBold'/>
                        </Border>
                        <StackPanel>
                            <StackPanel Orientation='Horizontal'>
                                <TextBlock Text='6. LUT 上限扩容至 512 个（仅 S5助手 3.5.0）' Foreground='#F0F3F7' FontSize='12.8' FontWeight='Bold'/>
                                <TextBlock x:Name='TxtSizeLut512' Text='  (lut17.s5p · 67.7 KB)' Foreground='#F0AD14' FontSize='11' VerticalAlignment='Center'/>
                            </StackPanel>
                            <TextBlock Text='原版最多只识别 256 个 LUT（3.5.0 画廊 286 款装不下），装此项后上限翻倍至 512 个，完整保留 3.5.0 格调跟随与双 LUT 叠加（自动备份 lut17.bak，随时可还原）。' Foreground='#9BA7B8' FontSize='11' Margin='0,2.5,0,0' TextWrapping='Wrap' LineHeight='15.5'/>
                        </StackPanel>
                    </DockPanel>
                </CheckBox>
                    </StackPanel>
                </ScrollViewer>
            </Grid>
        </Border>

        <!-- 安全风险提示条 -->
        <Border Grid.Row='3' Background='#1E1A12' BorderBrush='#4D3B16' BorderThickness='1' CornerRadius='8' Margin='0,0,0,10'>
            <DockPanel>
                <Border DockPanel.Dock='Left' Width='4' Background='#F0AD14' CornerRadius='8,0,0,8'/>
                <TextBlock Margin='11,7,12,7' Foreground='#E5C67E' FontSize='11.3' TextWrapping='Wrap' LineHeight='16.5'
                           Text='使用提醒：① 所有功能都只装在 SD 卡里，不刷相机系统，随时可一键卸载还原；② 机内清卡后照片无法恢复，重要照片请先备份，清理中途别拔卡或抠电池；③ 清完建议按提示重启相机刷新相册。'/>
            </DockPanel>
        </Border>

        <!-- 操作按钮区 -->
        <Grid Grid.Row='4' Margin='0,0,0,10'>
            <Grid.ColumnDefinitions>
                <ColumnDefinition Width='*'/>
                <ColumnDefinition Width='10'/>
                <ColumnDefinition Width='186'/>
            </Grid.ColumnDefinitions>
            <Button x:Name='BtnDeploy' Grid.Column='0' Style='{StaticResource PrimaryBtn}' Content='一键安装勾选功能到 SD 卡'/>
            <Button x:Name='BtnUninstall' Grid.Column='2' Style='{StaticResource SecondaryBtn}' Content='卸载 / 还原勾选项'/>
        </Grid>

        <!-- 实时日志终端 -->
        <Border Grid.Row='5' Background='#161B22' BorderBrush='#262E3A' BorderThickness='1' CornerRadius='12' Padding='12,9'>
            <Grid>
                <Grid.RowDefinitions>
                    <RowDefinition Height='Auto'/>
                    <RowDefinition Height='*'/>
                </Grid.RowDefinitions>
                <TextBlock Grid.Row='0' Text='操作日志' Foreground='#7E8999' FontSize='11.2' FontWeight='SemiBold' Margin='2,0,0,5'/>
                <Border Grid.Row='1' Background='#0B0E13' BorderBrush='#1F2631' BorderThickness='1' CornerRadius='7' Padding='8,5'>
                    <RichTextBox x:Name='RtbLog' Background='Transparent' BorderThickness='0' IsReadOnly='True'
                                 Foreground='#D3DBE6' FontFamily='Consolas, Microsoft YaHei UI' FontSize='11.5'
                                 VerticalScrollBarVisibility='Auto'>
                        <FlowDocument PagePadding='0' LineHeight='17'/>
                    </RichTextBox>
                </Border>
            </Grid>
        </Border>

        <!-- 底部信息栏 -->
        <DockPanel Grid.Row='6' Margin='2,8,2,0'>
            <TextBlock DockPanel.Dock='Right' Text='基于 LumiMod/Luminol 开源框架' Foreground='#646F80' FontSize='11'/>
            <TextBlock Text='相机内入口：MENU → 设置 → 其他 → Luminol（或通过 menukey 绑定实体键一键唤起）' Foreground='#7E8999' FontSize='11'/>
        </DockPanel>
    </Grid>
</Window>";

        private const string AboutWindowXaml = @"
<Window xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation'
        xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'
        Title='关于 · LUMIX S5 Luminol 增强插件工具箱'
        Width='560' Height='626'
        ResizeMode='NoResize'
        WindowStartupLocation='CenterOwner'
        Background='#0E1116'
        Foreground='#F0F3F7'
        FontFamily='Microsoft YaHei UI, Segoe UI'
        UseLayoutRounding='True'
        SnapsToDevicePixels='True'
        TextOptions.TextFormattingMode='Ideal'
        TextOptions.TextRenderingMode='ClearType'>
    <Window.Resources>
        <Style x:Key='AboutPrimaryBtn' TargetType='Button'>
            <Setter Property='Background' Value='#F0AD14'/>
            <Setter Property='Foreground' Value='#111418'/>
            <Setter Property='FontSize' Value='13'/>
            <Setter Property='FontWeight' Value='Bold'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' CornerRadius='8' Padding='16,0'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#F7BC31'/>
                            </Trigger>
                            <Trigger Property='IsPressed' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#D4960D'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
        <Style x:Key='AboutLinkBtn' TargetType='Button'>
            <Setter Property='Background' Value='#222A36'/>
            <Setter Property='Foreground' Value='#F0AD14'/>
            <Setter Property='BorderBrush' Value='#3A4557'/>
            <Setter Property='FontSize' Value='11.5'/>
            <Setter Property='FontWeight' Value='SemiBold'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' BorderBrush='{TemplateBinding BorderBrush}'
                                BorderThickness='1' CornerRadius='7' Padding='12,5'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#2E3848'/>
                                <Setter TargetName='bd' Property='BorderBrush' Value='#F0AD14'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
    </Window.Resources>
    <Grid Margin='24,20,24,20'>
        <Grid.RowDefinitions>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='*'/>
            <RowDefinition Height='Auto'/>
        </Grid.RowDefinitions>

        <StackPanel Grid.Row='0' Margin='0,0,0,14'>
            <TextBlock Text='LUMIX DC-S5 / S5D  ·  LUMINOL MODULAR SUITE' Foreground='#F0AD14' FontSize='11' FontWeight='Bold'/>
            <TextBlock x:Name='TxtAboutTitle' Text='LUMIX S5 Luminol 增强插件工具箱' FontSize='17.5' FontWeight='Bold' Foreground='#F4F7FA' Margin='0,4,0,0'/>
        </StackPanel>

        <!-- 作者与开源来源 -->
        <Border Grid.Row='1' Background='#161B22' BorderBrush='#262E3A' BorderThickness='1' CornerRadius='10' Padding='16,14' Margin='0,0,0,12'>
            <StackPanel>
                <TextBlock x:Name='TxtAboutMeta' Foreground='#DCE3EC' FontSize='12.2' LineHeight='20' TextWrapping='Wrap'/>
                <Border Background='#10141B' BorderBrush='#222935' BorderThickness='1' CornerRadius='7' Padding='12,9' Margin='0,10,0,0'>
                    <DockPanel>
                        <Button x:Name='BtnOpenAuthorGitHub' DockPanel.Dock='Right' Content='项目仓库'
                                Style='{StaticResource AboutLinkBtn}' VerticalAlignment='Center'/>
                        <StackPanel VerticalAlignment='Center' Margin='0,0,10,0'>
                            <TextBlock Text='作者：kongbai9420 · 项目主页' Foreground='#F0F3F7' FontSize='12' FontWeight='SemiBold'/>
                            <TextBlock Text='https://github.com/kongbai9420/lumix-s5-luminol-tools' Foreground='#7E8999' FontSize='11' Margin='0,2,0,0'/>
                        </StackPanel>
                    </DockPanel>
                </Border>
                <Border Background='#10141B' BorderBrush='#222935' BorderThickness='1' CornerRadius='7' Padding='12,9' Margin='0,8,0,0'>
                    <DockPanel>
                        <Button x:Name='BtnOpenGitHub' DockPanel.Dock='Right' Content='Luminol 仓库'
                                Style='{StaticResource AboutLinkBtn}' VerticalAlignment='Center'/>
                        <StackPanel VerticalAlignment='Center' Margin='0,0,10,0'>
                            <TextBlock Text='开源框架来源与致谢：LumiMod / Luminol (MIT)' Foreground='#F0F3F7' FontSize='12' FontWeight='SemiBold'/>
                            <TextBlock Text='https://github.com/LumiMod/Luminol' Foreground='#7E8999' FontSize='11' Margin='0,2,0,0'/>
                        </StackPanel>
                    </DockPanel>
                </Border>
            </StackPanel>
        </Border>

        <!-- 风险提示与免责声明 -->
        <Border Grid.Row='2' Background='#1E1A12' BorderBrush='#523E17' BorderThickness='1' CornerRadius='10' Padding='16,12' Margin='0,0,0,14'>
            <StackPanel>
                <TextBlock Text='风险提示与使用须知' Foreground='#F5B934' FontSize='13' FontWeight='Bold' Margin='0,0,0,8'/>
                <TextBlock Foreground='#E5D9BF' FontSize='11.8' LineHeight='19.5' TextWrapping='Wrap'
                           Text='1. 纯 SD 卡安全架构：所有模块均仅写入 SD 卡，不修改机身 NAND / EEPROM；删掉插件或还原 S5_DK.BAK 即可 100% 恢复原样。&#10;2. 安全清卡白名单：cleansd.s5p 仅清理 DCIM 及可选 PRIVATE 缓存，绝不触碰 S5_DK.BIN、MODS\ 与 LUT\；但文件删除不可恢复，请务必先备份重要素材。&#10;3. 操作规范：机内清理期间切勿断电、抠电池或热拔 SD 卡；清理完毕建议重启相机刷新回放缩略图索引。&#10;4. 免责声明：首次使用请先在测试卡上验证；本工具按“现状”提供，作者不对误操作、异常断电或固件版本差异造成的数据损失承担责任。'/>
            </StackPanel>
        </Border>

        <Button x:Name='BtnCloseAbout' Grid.Row='3' Content='我知道了' HorizontalAlignment='Right' Width='112' Height='36'
                Style='{StaticResource AboutPrimaryBtn}'/>
    </Grid>
</Window>";

        private const string OnlineSoundWindowXaml = @"
<Window xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation'
        xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'
        Title='在线社区音效库 · 索尼云创 (sony.leonardsaikou.top)'
        Width='720' Height='620'
        ResizeMode='CanMinimize'
        WindowStartupLocation='CenterOwner'
        Background='#0E1116'
        Foreground='#F0F3F7'
        FontFamily='Microsoft YaHei UI, Segoe UI'
        UseLayoutRounding='True'
        SnapsToDevicePixels='True'
        TextOptions.TextFormattingMode='Ideal'
        TextOptions.TextRenderingMode='ClearType'>
    <Window.Resources>
        <Style x:Key='OPrimaryBtn' TargetType='Button'>
            <Setter Property='Background' Value='#F0AD14'/>
            <Setter Property='Foreground' Value='#111418'/>
            <Setter Property='FontSize' Value='13'/>
            <Setter Property='FontWeight' Value='Bold'/>
            <Setter Property='Height' Value='38'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' CornerRadius='8' Padding='16,0'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'><Setter TargetName='bd' Property='Background' Value='#F7BC31'/></Trigger>
                            <Trigger Property='IsPressed' Value='True'><Setter TargetName='bd' Property='Background' Value='#D4960D'/></Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Background' Value='#252B35'/>
                                <Setter Property='Foreground' Value='#646F80'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
        <Style x:Key='OSmallBtn' TargetType='Button'>
            <Setter Property='Background' Value='#1C222C'/>
            <Setter Property='Foreground' Value='#E2E7EF'/>
            <Setter Property='BorderBrush' Value='#313A48'/>
            <Setter Property='FontSize' Value='11.5'/>
            <Setter Property='Height' Value='28'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' BorderBrush='{TemplateBinding BorderBrush}'
                                BorderThickness='1' CornerRadius='7' Padding='10,0'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#27303E'/>
                                <Setter TargetName='bd' Property='BorderBrush' Value='#F0AD14'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'><Setter TargetName='bd' Property='Opacity' Value='0.45'/></Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
        <Style x:Key='SoundCheck' TargetType='CheckBox'>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='CheckBox'>
                        <Border x:Name='box' Width='18' Height='18' CornerRadius='5'
                                Background='#11151C' BorderBrush='#485468' BorderThickness='1.5'>
                            <Path x:Name='chk' Data='M 3,9 L 7,13 L 14,4' Stroke='#111418' StrokeThickness='2.2'
                                  StrokeStartLineCap='Round' StrokeEndLineCap='Round' StrokeLineJoin='Round' Visibility='Collapsed'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsChecked' Value='True'>
                                <Setter TargetName='box' Property='Background' Value='#F0AD14'/>
                                <Setter TargetName='box' Property='BorderBrush' Value='#F0AD14'/>
                                <Setter TargetName='chk' Property='Visibility' Value='Visible'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
        <Style TargetType='ScrollBar'>
            <Setter Property='Width' Value='7'/>
            <Setter Property='Background' Value='Transparent'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='ScrollBar'>
                        <Grid Background='Transparent'>
                            <Track x:Name='PART_Track' IsDirectionReversed='True'>
                                <Track.Thumb>
                                    <Thumb><Thumb.Template><ControlTemplate TargetType='Thumb'>
                                        <Border Background='#343E4E' CornerRadius='3.5' Margin='1'/>
                                    </ControlTemplate></Thumb.Template></Thumb>
                                </Track.Thumb>
                            </Track>
                        </Grid>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
    </Window.Resources>

    <Grid Margin='20,16,20,16'>
        <Grid.RowDefinitions>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='*'/>
            <RowDefinition Height='Auto'/>
        </Grid.RowDefinitions>

        <DockPanel Grid.Row='0' Margin='0,0,0,12'>
            <StackPanel DockPanel.Dock='Right' Orientation='Horizontal' VerticalAlignment='Center'>
                <Button x:Name='BtnOnlineRefresh' Style='{StaticResource OSmallBtn}' Content='刷新列表' Margin='0,0,6,0'/>
                <Button x:Name='BtnOpenSourceSite' Style='{StaticResource OSmallBtn}' Content='访问原站 ↗' Foreground='#F0AD14'/>
            </StackPanel>
            <StackPanel>
                <TextBlock Text='COMMUNITY SOUND LIBRARY  ·  SONY.LEONARDSAIKOU.TOP' Foreground='#F0AD14' FontSize='10.5' FontWeight='Bold'/>
                <TextBlock Text='在线社区音效库（试听并多选导入 SD 卡）' FontSize='18' FontWeight='Bold' Foreground='#F4F7FA' Margin='0,2,0,0'/>
            </StackPanel>
        </DockPanel>

        <!-- 筛选与搜索栏 -->
        <DockPanel Grid.Row='1' Margin='0,0,0,10'>
            <StackPanel DockPanel.Dock='Right' Orientation='Horizontal' VerticalAlignment='Center'>
                <Button x:Name='BtnSelAllOnline' Style='{StaticResource OSmallBtn}' Content='全选当前' Margin='0,0,6,0'/>
                <Button x:Name='BtnClrAllOnline' Style='{StaticResource OSmallBtn}' Content='取消全选'/>
            </StackPanel>
            <StackPanel Orientation='Horizontal' VerticalAlignment='Center'>
                <ComboBox x:Name='CmbCategory' Width='104' Height='28' Margin='0,0,8,0' SelectedIndex='0' VerticalContentAlignment='Center'>
                    <ComboBoxItem Content='全部分类'/>
                    <ComboBoxItem Content='机械感'/>
                    <ComboBoxItem Content='胶片机'/>
                    <ComboBoxItem Content='电子音'/>
                    <ComboBoxItem Content='趣味'/>
                    <ComboBoxItem Content='其他'/>
                </ComboBox>
                <Border Background='#141922' BorderBrush='#2E3746' BorderThickness='1' CornerRadius='7' Width='230' Height='28'>
                    <TextBox x:Name='TxtSearchSound' Background='Transparent' BorderThickness='0' Foreground='#F0F3F7'
                             CaretBrush='#F0AD14' VerticalContentAlignment='Center' Padding='8,0' FontSize='12'/>
                </Border>
                <TextBlock x:Name='TxtOnlineCount' Text='正在拉取...' Foreground='#8B95A5' FontSize='11.5' Margin='10,0,0,0' VerticalAlignment='Center'/>
            </StackPanel>
        </DockPanel>

        <!-- 音效列表 -->
        <Border Grid.Row='2' Background='#10141B' BorderBrush='#242C38' BorderThickness='1' CornerRadius='10' Padding='8'>
            <Grid>
                <ListBox x:Name='LstOnlineSounds' Background='Transparent' BorderThickness='0'
                         ScrollViewer.HorizontalScrollBarVisibility='Disabled'>
                    <ListBox.ItemContainerStyle>
                        <Style TargetType='ListBoxItem'>
                            <Setter Property='Padding' Value='0'/>
                            <Setter Property='Margin' Value='0,0,0,6'/>
                            <Setter Property='HorizontalContentAlignment' Value='Stretch'/>
                            <Setter Property='Template'>
                                <Setter.Value>
                                    <ControlTemplate TargetType='ListBoxItem'>
                                        <Border x:Name='bd' Background='#181E27' BorderBrush='#27303E' BorderThickness='1' CornerRadius='8' Padding='10,8'>
                                            <ContentPresenter/>
                                        </Border>
                                        <ControlTemplate.Triggers>
                                            <Trigger Property='IsMouseOver' Value='True'>
                                                <Setter TargetName='bd' Property='Background' Value='#1E2632'/>
                                                <Setter TargetName='bd' Property='BorderBrush' Value='#3A4659'/>
                                            </Trigger>
                                        </ControlTemplate.Triggers>
                                    </ControlTemplate>
                                </Setter.Value>
                            </Setter>
                        </Style>
                    </ListBox.ItemContainerStyle>
                    <ListBox.ItemTemplate>
                        <DataTemplate>
                            <DockPanel>
                                <CheckBox DockPanel.Dock='Left' Style='{StaticResource SoundCheck}'
                                          IsChecked='{Binding IsChecked, Mode=TwoWay}' VerticalAlignment='Center' Margin='2,0,12,0'/>
                                <Button DockPanel.Dock='Right' Style='{StaticResource OSmallBtn}'
                                        Content='{Binding PlayBtnText}' Tag='{Binding}' Width='62' VerticalAlignment='Center' Margin='10,0,0,0'/>
                                <StackPanel VerticalAlignment='Center'>
                                    <StackPanel Orientation='Horizontal'>
                                        <TextBlock Text='{Binding Title}' Foreground='#F0F3F7' FontSize='13' FontWeight='SemiBold'/>
                                        <Border Background='#252C38' CornerRadius='4' Padding='6,1' Margin='8,0,0,0' VerticalAlignment='Center'>
                                            <TextBlock Text='{Binding Category}' Foreground='#F0AD14' FontSize='10.5'/>
                                        </Border>
                                        <TextBlock Text='{Binding DurationText}' Foreground='#7E8999' FontSize='11' Margin='8,0,0,0' VerticalAlignment='Center'/>
                                    </StackPanel>
                                    <TextBlock Text='{Binding MetaLine}' Foreground='#8B95A5' FontSize='11' Margin='0,3,0,0' TextTrimming='CharacterEllipsis'/>
                                </StackPanel>
                            </DockPanel>
                        </DataTemplate>
                    </ListBox.ItemTemplate>
                </ListBox>
                <TextBlock x:Name='TxtOnlineEmpty' Text='正在从索尼云创社区拉取音效列表...' Foreground='#8B95A5'
                           FontSize='13' HorizontalAlignment='Center' VerticalAlignment='Center'/>
            </Grid>
        </Border>

        <!-- 底部导入栏 -->
        <DockPanel Grid.Row='3' Margin='0,12,0,0'>
            <Button x:Name='BtnOnlineImport' DockPanel.Dock='Right' Style='{StaticResource OPrimaryBtn}'
                    Content='一键下载并导入已勾选到 SD 卡'/>
            <TextBlock x:Name='TxtOnlineFoot' VerticalAlignment='Center' Margin='0,0,12,0' Foreground='#7E8999' FontSize='11' TextWrapping='Wrap'
                       Text='音频源自索尼云创社区作者分享，按需实时下载并保留原作者署名，仅供个人非商用使用。'/>
        </DockPanel>
    </Grid>
</Window>";

        private Window _win;
        private Border _pluginBadgeBorder;
        private TextBlock _txtPluginBadge;
        private ListBox _lstDrives;
        private StackPanel _emptyDrivesPanel;
        private TextBlock _txtCardStatus;
        private CheckBox _chkCleanSd;
        private CheckBox _chkMenuKey;
        private CheckBox _chkSfxLib;
        private CheckBox _chkPoseRef;
        private CheckBox _chkFocusCore;
        private CheckBox _chkLut512;
        private Border _pillCleanSd, _pillMenuKey, _pillSfxLib, _pillPoseRef, _pillFocusCore, _pillLut512;
        private TextBlock _txtPillCleanSd, _txtPillMenuKey, _txtPillSfxLib, _txtPillPoseRef, _txtPillFocusCore, _txtPillLut512;
        private TextBlock _txtSizeCleanSd, _txtSizeMenuKey, _txtSizeSfxLib, _txtSizePoseRef, _txtSizeCore, _txtSizeLut512;
        private Button _btnRefresh, _btnOpenDir, _btnOnlineAudio, _btnImportAudio, _btnImportPoses, _btnImportRefs, _btnDeploy, _btnUninstall, _btnCheckUpdate, _btnAbout;
        private RichTextBox _rtbLog;

        private readonly ObservableCollection<DriveItemViewModel> _drives = new ObservableCollection<DriveItemViewModel>();
        private readonly DispatcherTimer _hotplugTimer = new DispatcherTimer();

        private ReleaseInfo _latestRelease;
        private volatile bool _checkingUpdate;
        private volatile bool _downloadingUpdate;

        private byte[] _cleanSdBytes;
        private byte[] _menuKeyBytes;
        private byte[] _sfxBytes;
        private byte[] _poseBytes;
        private byte[] _coreBytes;
        private byte[] _core350Bytes;
        private byte[] _lut512Bytes;
        private uint _pluginAbiMajor = LuminolAbi.EXPECTED_ABI_MAJOR;
        private uint _cleanSdCrc32;
        private uint _menuKeyCrc32;
        private uint _sfxCrc32;
        private uint _poseCrc32;
        private uint _coreL1Crc32;
        private uint _core350L1Crc32;
        private uint _lut512Crc32;
        private Version _cleanSdVer;
        private Version _menuKeyVer;
        private Version _sfxVer;
        private Version _poseVer;
        private Version _coreL1Ver;
        private Version _core350L1Ver;
        private Version _lut512Ver;
        private ImageSource _appIcon;

        private static ImageSource LoadEmbeddedIcon()
        {
            try
            {
                using (Stream s = Assembly.GetExecutingAssembly().GetManifestResourceStream("app_icon.ico"))
                {
                    if (s == null) return null;
                    var ms = new MemoryStream();
                    s.CopyTo(ms);
                    ms.Position = 0;
                    var decoder = new IconBitmapDecoder(ms, BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad);
                    if (decoder.Frames.Count > 0)
                    {
                        var best = decoder.Frames.OrderByDescending(f => f.PixelWidth).First();
                        best.Freeze();
                        return best;
                    }
                }
            }
            catch { }
            return null;
        }

        private static byte[] LoadAsset(string fileName)
        {
            string exeDir = AppDomain.CurrentDomain.BaseDirectory;
            string[] candidates =
            {
                Path.Combine(exeDir, fileName),
                Path.Combine(exeDir, Path.Combine("构建产物", fileName)),
                Path.Combine(exeDir, Path.Combine(@"..\构建产物", fileName))
            };
            foreach (string p in candidates)
            {
                string full = Path.GetFullPath(p);
                if (File.Exists(full)) return File.ReadAllBytes(full);
            }
            using (Stream s = Assembly.GetExecutingAssembly().GetManifestResourceStream(fileName))
            {
                if (s == null) return null;
                using (var ms = new MemoryStream())
                {
                    s.CopyTo(ms);
                    return ms.ToArray();
                }
            }
        }

        private void Run(string[] args)
        {
            var app = new Application();
            _appIcon = LoadEmbeddedIcon();
            _win = (Window)XamlReader.Parse(MainWindowXaml);
            if (_appIcon != null) _win.Icon = _appIcon;

            _pluginBadgeBorder = (Border)_win.FindName("PluginBadgeBorder");
            _txtPluginBadge = (TextBlock)_win.FindName("TxtPluginBadge");
            _lstDrives = (ListBox)_win.FindName("LstDrives");
            _emptyDrivesPanel = (StackPanel)_win.FindName("EmptyDrivesPanel");
            _txtCardStatus = (TextBlock)_win.FindName("TxtCardStatus");

            _chkCleanSd = (CheckBox)_win.FindName("ChkCleanSd");
            _chkMenuKey = (CheckBox)_win.FindName("ChkMenuKey");
            _chkSfxLib = (CheckBox)_win.FindName("ChkSfxLib");
            _chkPoseRef = (CheckBox)_win.FindName("ChkPoseRef");
            _chkFocusCore = (CheckBox)_win.FindName("ChkFocusCore");
            _chkLut512 = (CheckBox)_win.FindName("ChkLut512");

            _pillCleanSd = (Border)_win.FindName("PillCleanSd");
            _pillMenuKey = (Border)_win.FindName("PillMenuKey");
            _pillSfxLib = (Border)_win.FindName("PillSfxLib");
            _pillPoseRef = (Border)_win.FindName("PillPoseRef");
            _pillFocusCore = (Border)_win.FindName("PillFocusCore");
            _pillLut512 = (Border)_win.FindName("PillLut512");
            _txtPillCleanSd = (TextBlock)_win.FindName("TxtPillCleanSd");
            _txtPillMenuKey = (TextBlock)_win.FindName("TxtPillMenuKey");
            _txtPillSfxLib = (TextBlock)_win.FindName("TxtPillSfxLib");
            _txtPillPoseRef = (TextBlock)_win.FindName("TxtPillPoseRef");
            _txtPillFocusCore = (TextBlock)_win.FindName("TxtPillFocusCore");
            _txtPillLut512 = (TextBlock)_win.FindName("TxtPillLut512");

            _txtSizeCleanSd = (TextBlock)_win.FindName("TxtSizeCleanSd");
            _txtSizeMenuKey = (TextBlock)_win.FindName("TxtSizeMenuKey");
            _txtSizeSfxLib = (TextBlock)_win.FindName("TxtSizeSfxLib");
            _txtSizePoseRef = (TextBlock)_win.FindName("TxtSizePoseRef");
            _txtSizeCore = (TextBlock)_win.FindName("TxtSizeCore");
            _txtSizeLut512 = (TextBlock)_win.FindName("TxtSizeLut512");

            _btnRefresh = (Button)_win.FindName("BtnRefresh");
            _btnOpenDir = (Button)_win.FindName("BtnOpenDir");
            _btnOnlineAudio = (Button)_win.FindName("BtnOnlineAudio");
            _btnImportAudio = (Button)_win.FindName("BtnImportAudio");
            _btnImportPoses = (Button)_win.FindName("BtnImportPoses");
            _btnImportRefs = (Button)_win.FindName("BtnImportRefs");
            _btnDeploy = (Button)_win.FindName("BtnDeploy");
            _btnUninstall = (Button)_win.FindName("BtnUninstall");
            _btnCheckUpdate = (Button)_win.FindName("BtnCheckUpdate");
            _btnAbout = (Button)_win.FindName("BtnAbout");
            _rtbLog = (RichTextBox)_win.FindName("RtbLog");

            _lstDrives.ItemsSource = _drives;
            _lstDrives.SelectionChanged += (s, e) => UpdateSelectedCardUi();
            _chkCleanSd.Checked += (s, e) => UpdateActionButtons();
            _chkCleanSd.Unchecked += (s, e) => UpdateActionButtons();
            _chkMenuKey.Checked += (s, e) => UpdateActionButtons();
            _chkMenuKey.Unchecked += (s, e) => UpdateActionButtons();
            _chkSfxLib.Checked += (s, e) => UpdateActionButtons();
            _chkSfxLib.Unchecked += (s, e) => UpdateActionButtons();
            _chkPoseRef.Checked += (s, e) => UpdateActionButtons();
            _chkPoseRef.Unchecked += (s, e) => UpdateActionButtons();
            _chkFocusCore.Checked += (s, e) => UpdateActionButtons();
            _chkFocusCore.Unchecked += (s, e) => UpdateActionButtons();
            _chkLut512.Checked += (s, e) => UpdateActionButtons();
            _chkLut512.Unchecked += (s, e) => UpdateActionButtons();

            _btnRefresh.Click += (s, e) => RefreshDrives(false);
            _btnOpenDir.Click += (s, e) => OpenSelectedDrive();
            _btnOnlineAudio.Click += (s, e) => ShowOnlineSoundLibrary();
            _btnImportAudio.Click += (s, e) => BatchImportAudio();
            _btnImportPoses.Click += (s, e) => ImportPosePackToSd();
            _btnImportRefs.Click += (s, e) => BatchImportRefPhotos();
            _btnDeploy.Click += (s, e) => DeploySelected();
            _btnUninstall.Click += (s, e) => UninstallSelected();
            _btnCheckUpdate.Click += (s, e) => OnCheckUpdateClicked();
            _btnAbout.Click += (s, e) => ShowAboutDialog();

            _hotplugTimer.Interval = TimeSpan.FromMilliseconds(600);
            _hotplugTimer.Tick += (s, e) =>
            {
                _hotplugTimer.Stop();
                RefreshDrives(true);
            };

            _win.SourceInitialized += (s, e) =>
            {
                NativeMethods.ApplyDarkTitleBar(_win);
                var src = HwndSource.FromHwnd(new WindowInteropHelper(_win).Handle);
                if (src != null) src.AddHook(WndProc);
            };

            _win.AllowDrop = true;
            _win.DragOver += (s, e) =>
            {
                e.Effects = e.Data.GetDataPresent(DataFormats.FileDrop) ? DragDropEffects.Copy : DragDropEffects.None;
                e.Handled = true;
            };
            _win.Drop += (s, e) =>
            {
                if (!e.Data.GetDataPresent(DataFormats.FileDrop)) return;
                var files = e.Data.GetData(DataFormats.FileDrop) as string[];
                if (files == null || files.Length == 0) return;
                OnFilesDroppedOnWindow(files);
            };

            LoadAllPayloads();
            RefreshDrives(false);

            if (args != null && args.Length >= 3 && args[0] == "--test-pose-zip")
            {
                PosePackHelper.PosePackInfo ti;
                string terr;
                if (!PosePackHelper.TryResolveAnySource(args[1], out ti, out terr))
                    throw new InvalidOperationException("TryResolveAnySource failed: " + terr);
                long tb; int pc; bool cr;
                PosePackHelper.InstallToSd(ti, args[2], out tb, out pc, out cr);
                return;
            }

            bool isPreview = (args != null && args.Length >= 2 && args[0] == "--render-preview");
            if (!isPreview)
            {
                StartUpdateCheck(true);
            }
            else
            {
                string outPng = args[1];
                _win.ShowInTaskbar = false;
                _win.Left = -20000;
                _win.Top = -20000;
                _win.Loaded += (s, e) =>
                {
                    _win.Dispatcher.BeginInvoke(DispatcherPriority.Render, new Action(() =>
                    {
                        var rtb = new RenderTargetBitmap(
                            (int)Math.Ceiling(_win.ActualWidth),
                            (int)Math.Ceiling(_win.ActualHeight),
                            96, 96, PixelFormats.Pbgra32);
                        rtb.Render(_win);
                        var enc = new PngBitmapEncoder();
                        enc.Frames.Add(BitmapFrame.Create(rtb));
                        using (var fs = File.Create(outPng)) enc.Save(fs);
                        _win.Close();
                    }));
                };
            }

            app.Run(_win);
        }

        private IntPtr WndProc(IntPtr hwnd, int msg, IntPtr wParam, IntPtr lParam, ref bool handled)
        {
            if (msg == NativeMethods.WM_DEVICECHANGE)
            {
                _hotplugTimer.Stop();
                _hotplugTimer.Start();
            }
            return IntPtr.Zero;
        }

        private void AppendLog(string tag, string msg, Brush tagBrush)
        {
            var p = _rtbLog.Document.Blocks.FirstBlock as Paragraph;
            if (p == null)
            {
                p = new Paragraph { Margin = new Thickness(0) };
                _rtbLog.Document.Blocks.Add(p);
            }
            if (p.Inlines.Count > 0) p.Inlines.Add(new LineBreak());

            p.Inlines.Add(new Run(string.Format("[{0:HH:mm:ss}] ", DateTime.Now)) { Foreground = AppBrushes.TextMuted });
            if (!string.IsNullOrEmpty(tag))
            {
                p.Inlines.Add(new Run("[" + tag + "] ") { Foreground = tagBrush, FontWeight = FontWeights.SemiBold });
            }
            p.Inlines.Add(new Run(msg) { Foreground = AppBrushes.TextPrimary });
            _rtbLog.ScrollToEnd();
        }

        private static void SetPill(Border b, TextBlock t, string text, Brush bg, Brush border, Brush fg)
        {
            b.Background = bg;
            b.BorderBrush = border;
            t.Text = text;
            t.Foreground = fg;
        }

        private void LoadAllPayloads()
        {
            int ready = 0;
            uint abi;

            _cleanSdBytes = LoadAsset("cleansd.s5p");
            if (_cleanSdBytes != null && LuminolAbi.TryReadPluginHeader(_cleanSdBytes, out abi, out _cleanSdCrc32))
            {
                _pluginAbiMajor = abi;
                _cleanSdVer = LuminolAbi.TryExtractEmbeddedVersion(_cleanSdBytes, "cleansd");
                string vStr = _cleanSdVer != null ? ("v" + _cleanSdVer.ToString(3)) : "未标版本";
                _txtSizeCleanSd.Text = string.Format("  (cleansd.s5p · {0} · {1:F1} KB)", vStr, _cleanSdBytes.Length / 1024.0);
                ready++;
            }
            else
            {
                _chkCleanSd.IsChecked = false;
                _chkCleanSd.IsEnabled = false;
                _txtSizeCleanSd.Text = "  (未找到 cleansd.s5p)";
            }

            _menuKeyBytes = LoadAsset("menukey.s5p");
            if (_menuKeyBytes != null && LuminolAbi.TryReadPluginHeader(_menuKeyBytes, out abi, out _menuKeyCrc32))
            {
                _menuKeyVer = LuminolAbi.TryExtractEmbeddedVersion(_menuKeyBytes, "menukey");
                string vStr = _menuKeyVer != null ? ("v" + _menuKeyVer.ToString(3)) : "未标版本";
                _txtSizeMenuKey.Text = string.Format("  (menukey.s5p · {0} · {1:F1} KB)", vStr, _menuKeyBytes.Length / 1024.0);
                ready++;
            }
            else
            {
                _chkMenuKey.IsChecked = false;
                _chkMenuKey.IsEnabled = false;
                _txtSizeMenuKey.Text = "  (未找到 menukey.s5p)";
            }

            _sfxBytes = LoadAsset("sfx.s5p");
            if (_sfxBytes != null && LuminolAbi.TryReadPluginHeader(_sfxBytes, out abi, out _sfxCrc32))
            {
                _sfxVer = LuminolAbi.TryExtractEmbeddedVersion(_sfxBytes, "sfx");
                string vStr = _sfxVer != null ? ("v" + _sfxVer.ToString(3)) : "未标版本";
                _txtSizeSfxLib.Text = string.Format("  (sfx.s5p · {0} · {1:F1} KB)", vStr, _sfxBytes.Length / 1024.0);
                ready++;
            }
            else
            {
                _chkSfxLib.IsChecked = false;
                _chkSfxLib.IsEnabled = false;
                _txtSizeSfxLib.Text = "  (未找到 sfx.s5p)";
            }

            _poseBytes = LoadAsset("pose.s5p");
            if (_poseBytes != null && LuminolAbi.TryReadPluginHeader(_poseBytes, out abi, out _poseCrc32))
            {
                _poseVer = LuminolAbi.TryExtractEmbeddedVersion(_poseBytes, "pose");
                string vStr = _poseVer != null ? ("v" + _poseVer.ToString(3)) : "v1.0.0";
                _txtSizePoseRef.Text = string.Format("  (pose.s5p · {0} · {1:F1} KB)", vStr, _poseBytes.Length / 1024.0);
                ready++;
            }
            else
            {
                _chkPoseRef.IsChecked = false;
                _chkPoseRef.IsEnabled = false;
                _txtSizePoseRef.Text = "  (未找到 pose.s5p)";
            }

            _coreBytes = LoadAsset("S5_DK.BIN");
            _core350Bytes = LoadAsset("S5_DK_350.BIN");
            uint coreAbi;
            bool ok322 = _coreBytes != null && LuminolAbi.TryReadCoreBytesCrc(_coreBytes, out coreAbi, out _coreL1Crc32);
            bool ok350 = _core350Bytes != null && LuminolAbi.TryReadCoreBytesCrc(_core350Bytes, out coreAbi, out _core350L1Crc32);
            if (ok322) _coreL1Ver = LuminolAbi.TryExtractEmbeddedVersion(_coreBytes, "s5dk_l1");
            if (ok350) _core350L1Ver = LuminolAbi.TryExtractEmbeddedVersion(_core350Bytes, "s5dk350_l1");

            if (ok322 && ok350)
            {
                _txtSizeCore.Text = string.Format("  (双版自适应: 3.2.2版 {0:F1} KB / 3.5.0版 {1:F1} KB)",
                    _coreBytes.Length / 1024.0, _core350Bytes.Length / 1024.0);
                ready++;
            }
            else if (ok322)
            {
                string vStr = _coreL1Ver != null ? ("v" + _coreL1Ver.ToString(3)) : "未标版本";
                _txtSizeCore.Text = string.Format("  (S5_DK.BIN · 3.2.2版 {0} · {1:F1} KB)", vStr, _coreBytes.Length / 1024.0);
                ready++;
            }
            else if (ok350)
            {
                string vStr = _core350L1Ver != null ? ("v" + _core350L1Ver.ToString(3)) : "未标版本";
                _txtSizeCore.Text = string.Format("  (S5_DK.BIN · 3.5.0版 {0} · {1:F1} KB)", vStr, _core350Bytes.Length / 1024.0);
                ready++;
            }
            else
            {
                _chkFocusCore.IsChecked = false;
                _chkFocusCore.IsEnabled = false;
                _txtSizeCore.Text = "  (未找到 S5_DK.BIN)";
            }

            _lut512Bytes = LoadAsset("lut17_512.s5p");
            if (_lut512Bytes != null && LuminolAbi.TryReadPluginHeader(_lut512Bytes, out abi, out _lut512Crc32))
            {
                _lut512Ver = LuminolAbi.TryExtractEmbeddedVersion(_lut512Bytes, "lut512");
                string vStr = _lut512Ver != null ? ("v" + _lut512Ver.ToString(3)) : "v1.0.0";
                _txtSizeLut512.Text = string.Format("  (lut17.s5p · 3.5.0扩容版 {0} · {1:F1} KB)", vStr, _lut512Bytes.Length / 1024.0);
                ready++;
            }
            else
            {
                _chkLut512.IsChecked = false;
                _chkLut512.IsEnabled = false;
                _txtSizeLut512.Text = "  (未找到 lut17_512.s5p)";
            }

            _txtPluginBadge.Text = string.Format("ABI v{0} · {1}/6 模块就绪", _pluginAbiMajor, ready);
            if (ready == 6)
            {
                _pluginBadgeBorder.Background = AppBrushes.GreenBg;
                _pluginBadgeBorder.BorderBrush = AppBrushes.GreenBorder;
                _txtPluginBadge.Foreground = AppBrushes.Green;
                AppendLog("就绪", string.Format("已加载全部 6 模块（通用插件 cleansd v{0} / menukey v{1} / sfx v{2} / pose v{3}；双版 L1 核心；3.5.0 LUT512 v{4}）。",
                    _cleanSdVer != null ? _cleanSdVer.ToString(3) : "?",
                    _menuKeyVer != null ? _menuKeyVer.ToString(3) : "?",
                    _sfxVer != null ? _sfxVer.ToString(3) : "?",
                    _poseVer != null ? _poseVer.ToString(3) : "?",
                    _lut512Ver != null ? _lut512Ver.ToString(3) : "?"), AppBrushes.Green);
            }
            else
            {
                _pluginBadgeBorder.Background = AppBrushes.AmberBg;
                _pluginBadgeBorder.BorderBrush = AppBrushes.AmberBorder;
                _txtPluginBadge.Foreground = AppBrushes.Amber;
                AppendLog("提示", string.Format("当前加载了 {0}/6 个可用模块。", ready), AppBrushes.Amber);
            }
        }

        private static bool ListContains(string listTxt, string name)
        {
            if (!File.Exists(listTxt)) return false;
            return File.ReadAllLines(listTxt, Encoding.UTF8)
                .Any(l => l.Trim().Equals(name, StringComparison.OrdinalIgnoreCase));
        }

        private void RefreshDrives(bool fromHotplug)
        {
            var prev = _lstDrives.SelectedItem as DriveItemViewModel;
            string prevRoot = prev != null ? prev.RootPath : null;

            _drives.Clear();
            foreach (DriveInfo d in DriveInfo.GetDrives())
            {
                try
                {
                    if (d.DriveType != DriveType.Removable || !d.IsReady) continue;

                    string root = d.RootDirectory.FullName;
                    string s5dkPath = Path.Combine(root, "S5_DK.BIN");
                    string s5dkBakPath = Path.Combine(root, "S5_DK.BAK");
                    string modsDir = Path.Combine(root, "MODS");
                    string listTxt = Path.Combine(modsDir, "LIST.TXT");

                    bool hasS5Dk = File.Exists(s5dkPath);
                    bool hasS5DkBak = File.Exists(s5dkBakPath);
                    uint coreAbi, coreCrc;
                    string coreDetail;
                    bool coreValid = LuminolAbi.TryReadCoreHeader(s5dkPath, out coreAbi, out coreCrc, out coreDetail);
                    long coreFileLen = hasS5Dk ? new FileInfo(s5dkPath).Length : 0L;
                    Version coreL1Ver350 = coreValid ? LuminolAbi.TryExtractFileVersion(s5dkPath, "s5dk350_l1") : null;
                    Version coreL1Ver322 = coreValid ? LuminolAbi.TryExtractFileVersion(s5dkPath, "s5dk_l1") : null;
                    Version coreL1Ver = coreL1Ver350 ?? coreL1Ver322;

                    bool hasL1Core = coreValid && (
                        (coreL1Ver != null) ||
                        (_coreL1Crc32 != 0u && coreCrc == _coreL1Crc32) ||
                        (_core350L1Crc32 != 0u && coreCrc == _core350L1Crc32));
                    bool isKnownStock322 = coreValid && coreCrc == 0xCCD1D05Fu;
                    bool isKnownStock350 = coreValid && coreCrc == 0xAFEE8C70u;
                    bool isUnknownStockCore = coreValid && !hasL1Core && !isKnownStock322 && !isKnownStock350;

                    int coreSeries = 0;
                    string coreSeriesLabel = "未知版本核心";
                    if (coreValid)
                    {
                        if (coreL1Ver350 != null || isKnownStock350)
                        {
                            coreSeries = 2;
                            coreSeriesLabel = "S5助手 3.5.0 核心（含触摸菜单）";
                        }
                        else if (coreL1Ver322 != null || isKnownStock322)
                        {
                            coreSeries = 1;
                            coreSeriesLabel = "S5助手 3.0.1~3.2.2 核心";
                        }
                        else if (coreFileLen >= 92000L)
                        {
                            coreSeries = 2;
                            coreSeriesLabel = "未知/更新版 Luminol 核心（≥92 KB）";
                        }
                        else
                        {
                            coreSeries = 1;
                            coreSeriesLabel = "未知/自定义 Luminol 核心（<92 KB）";
                        }
                    }

                    string cleanSdPath = Path.Combine(modsDir, "cleansd.s5p");
                    bool cleanFile = File.Exists(cleanSdPath);
                    bool cleanInList = ListContains(listTxt, "cleansd.s5p");
                    uint cleanAbi, cleanCrc = 0u;
                    if (cleanFile) LuminolAbi.TryReadPluginFileHeader(cleanSdPath, out cleanAbi, out cleanCrc);
                    Version cleanVer = cleanFile ? LuminolAbi.TryExtractFileVersion(cleanSdPath, "cleansd") : null;

                    string menuKeyPath = Path.Combine(modsDir, "menukey.s5p");
                    bool mkeyFile = File.Exists(menuKeyPath);
                    bool mkeyInList = ListContains(listTxt, "menukey.s5p");
                    uint mkeyAbi, mkeyCrc = 0u;
                    if (mkeyFile) LuminolAbi.TryReadPluginFileHeader(menuKeyPath, out mkeyAbi, out mkeyCrc);
                    Version mkeyVer = mkeyFile ? LuminolAbi.TryExtractFileVersion(menuKeyPath, "menukey") : null;

                    string sfxPath = Path.Combine(modsDir, "sfx.s5p");
                    bool sfxFile = File.Exists(sfxPath);
                    bool sfxBak = File.Exists(Path.Combine(modsDir, "sfx.bak"));
                    bool sfxInList = ListContains(listTxt, "sfx.s5p");
                    uint sfxAbi, sfxCrc = 0u;
                    if (sfxFile) LuminolAbi.TryReadPluginFileHeader(sfxPath, out sfxAbi, out sfxCrc);
                    Version sfxVer = sfxFile ? LuminolAbi.TryExtractFileVersion(sfxPath, "sfx") : null;

                    string lutPath = Path.Combine(modsDir, "lut17.s5p");
                    bool lutFile = File.Exists(lutPath);
                    bool lutBak = File.Exists(Path.Combine(modsDir, "lut17.bak"));
                    bool lutInList = ListContains(listTxt, "lut17.s5p");
                    uint lutAbi, lutCrc = 0u;
                    if (lutFile) LuminolAbi.TryReadPluginFileHeader(lutPath, out lutAbi, out lutCrc);
                    Version lut512Ver = lutFile ? LuminolAbi.TryExtractFileVersion(lutPath, "lut512") : null;

                    string posePath = Path.Combine(modsDir, "pose.s5p");
                    bool poseFile = File.Exists(posePath);
                    bool poseInList = ListContains(listTxt, "pose.s5p");
                    uint poseAbi, poseCrc = 0u;
                    if (poseFile) LuminolAbi.TryReadPluginFileHeader(posePath, out poseAbi, out poseCrc);
                    Version poseVer = poseFile ? LuminolAbi.TryExtractFileVersion(posePath, "pose") : null;
                    bool hasPosePack = File.Exists(Path.Combine(root, @"POSES\INDEX.BIN")) ||
                                       File.Exists(Path.Combine(root, @"LUMIX\POSES\INDEX.BIN"));
                    bool hasRefPack = File.Exists(Path.Combine(root, @"REFS\INDEX.BIN")) ||
                                      File.Exists(Path.Combine(root, @"LUMIX\REFS\INDEX.BIN"));

                    bool compat = hasS5Dk && coreValid && coreAbi == _pluginAbiMajor;
                    bool mismatch = hasS5Dk && (!coreValid || coreAbi != _pluginAbiMajor);

                    string lbl = string.IsNullOrWhiteSpace(d.VolumeLabel) ? "可移动磁盘" : d.VolumeLabel;
                    double totalGb = d.TotalSize / (1024.0 * 1024.0 * 1024.0);
                    double freeGb = d.AvailableFreeSpace / (1024.0 * 1024.0 * 1024.0);

                    string pillText;
                    Brush pillBg, pillBorder, pillFg, drvBg, drvFg, detailFg;
                    if (mismatch)
                    {
                        pillText = "ABI 不兼容";
                        pillBg = AppBrushes.RedBg; pillBorder = AppBrushes.RedBorder; pillFg = AppBrushes.Red;
                        drvBg = AppBrushes.RedBg; drvFg = AppBrushes.Red; detailFg = AppBrushes.Red;
                    }
                    else if (compat)
                    {
                        int installedCnt = ((cleanFile && cleanInList) ? 1 : 0) +
                                           ((mkeyFile && mkeyInList) ? 1 : 0) +
                                           ((sfxFile && sfxInList && sfxVer != null) ? 1 : 0) +
                                           ((poseFile && poseInList) ? 1 : 0) +
                                           (hasL1Core ? 1 : 0) +
                                           ((lutFile && lutInList && lut512Ver != null) ? 1 : 0);
                        pillText = installedCnt > 0 ? string.Format("兼容 · 已装 {0} 项", installedCnt) : "兼容 · 待部署";
                        pillBg = installedCnt > 0 ? AppBrushes.GreenBg : AppBrushes.AmberBg;
                        pillBorder = installedCnt > 0 ? AppBrushes.GreenBorder : AppBrushes.AmberBorder;
                        pillFg = installedCnt > 0 ? AppBrushes.Green : AppBrushes.Amber;
                        drvBg = AppBrushes.GreenBg; drvFg = AppBrushes.Green; detailFg = AppBrushes.Green;
                    }
                    else
                    {
                        pillText = "未检出核心";
                        pillBg = AppBrushes.NeutralBg; pillBorder = AppBrushes.NeutralBorder; pillFg = AppBrushes.TextMuted;
                        drvBg = AppBrushes.NeutralBg; drvFg = AppBrushes.TextPrimary; detailFg = AppBrushes.TextMuted;
                    }

                    string coreLine = coreValid
                        ? string.Format("{0} · ABI v{1} · {2:F1} KB", coreSeriesLabel, coreAbi, coreFileLen / 1024.0)
                        : coreDetail;
                    if (hasL1Core)
                    {
                        coreLine += coreL1Ver != null
                            ? string.Format("（L1焦点优化 v{0}）", coreL1Ver.ToString(3))
                            : "（已启用 L1 焦点优化）";
                    }

                    _drives.Add(new DriveItemViewModel
                    {
                        RootPath = root,
                        DriveBadge = root.TrimEnd('\\'),
                        TitleLine = string.Format("{0}   ·   总容量 {1:F1} GB（可用 {2:F1} GB）", lbl, totalGb, freeGb),
                        CoreDetail = coreLine,
                        StatusPillText = pillText,
                        DriveBg = drvBg, DriveFg = drvFg, DetailFg = detailFg,
                        PillBg = pillBg, PillBorder = pillBorder, PillFg = pillFg,
                        HasS5Dk = hasS5Dk, HasS5DkBak = hasS5DkBak,
                        CoreHeaderValid = coreValid, CoreAbiMajor = coreAbi, CoreCrc32 = coreCrc,
                        CoreL1Ver = coreL1Ver, HasL1FocusCore = hasL1Core,
                        CoreSeries = coreSeries, CoreSeriesLabel = coreSeriesLabel,
                        IsUnknownStockCore = isUnknownStockCore, CoreFileSize = coreFileLen,
                        CleanSdFileExists = cleanFile, CleanSdInList = cleanInList, CleanSdCrc32 = cleanCrc, CleanSdVer = cleanVer,
                        MenuKeyFileExists = mkeyFile, MenuKeyInList = mkeyInList, MenuKeyCrc32 = mkeyCrc, MenuKeyVer = mkeyVer,
                        SfxFileExists = sfxFile, SfxBakExists = sfxBak, SfxInList = sfxInList, SfxCrc32 = sfxCrc, SfxVer = sfxVer,
                        Lut512FileExists = lutFile, Lut512BakExists = lutBak, Lut512InList = lutInList, Lut512Crc32 = lutCrc, Lut512Ver = lut512Ver,
                        PoseFileExists = poseFile, PoseInList = poseInList, PoseCrc32 = poseCrc, PoseVer = poseVer,
                        HasPosePack = hasPosePack, HasRefPack = hasRefPack,
                        IsCompatible = compat, IsAbiMismatch = mismatch
                    });
                }
                catch { }
            }

            if (_drives.Count > 0)
            {
                _emptyDrivesPanel.Visibility = Visibility.Collapsed;
                int idx = -1;
                if (prevRoot != null)
                {
                    for (int i = 0; i < _drives.Count; i++)
                        if (_drives[i].RootPath.Equals(prevRoot, StringComparison.OrdinalIgnoreCase)) { idx = i; break; }
                }
                if (idx < 0)
                {
                    for (int i = 0; i < _drives.Count; i++)
                        if (_drives[i].IsCompatible) { idx = i; break; }
                }
                if (idx < 0) idx = 0;
                _lstDrives.SelectedIndex = idx;

                AppendLog(fromHotplug ? "热插拔" : "检测",
                    string.Format("发现 {0} 个可移动磁盘，已完成 ABI 版本与已装模块扫描。", _drives.Count), AppBrushes.Amber);
            }
            else
            {
                _emptyDrivesPanel.Visibility = Visibility.Visible;
                if (!fromHotplug)
                    AppendLog("检测", "未检测到已插入的可移动磁盘。", AppBrushes.TextMuted);
            }

            UpdateSelectedCardUi();
        }

        private static void UpdatePluginVersionPill(
            Border pill, TextBlock txt,
            bool fileExists, bool inList, Version installedVer, uint installedCrc,
            Version bundledVer, uint bundledCrc)
        {
            if (!fileExists)
            {
                SetPill(pill, txt, "未安装", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
                return;
            }
            if (!inList)
            {
                string v = installedVer != null ? (" v" + installedVer.ToString(3)) : "";
                SetPill(pill, txt, "未启用" + v, AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                return;
            }
            if (installedVer == null)
            {
                string bv = bundledVer != null ? ("v" + bundledVer.ToString(3)) : "新版";
                SetPill(pill, txt, "可升级 旧版 → " + bv, AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                return;
            }
            if (bundledVer != null)
            {
                int cmp = installedVer.CompareTo(bundledVer);
                if (cmp < 0)
                {
                    SetPill(pill, txt, string.Format("可升级 v{0} → v{1}", installedVer.ToString(3), bundledVer.ToString(3)),
                        AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                    return;
                }
                if (cmp > 0)
                {
                    SetPill(pill, txt, string.Format("卡内更新 v{0}", installedVer.ToString(3)),
                        AppBrushes.GreenBg, AppBrushes.GreenBorder, AppBrushes.Green);
                    return;
                }
            }
            if (bundledCrc != 0u && installedCrc != bundledCrc)
            {
                SetPill(pill, txt, string.Format("同版本可覆盖 v{0}", installedVer.ToString(3)),
                    AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                return;
            }
            SetPill(pill, txt, string.Format("已是最新 v{0}", installedVer.ToString(3)),
                AppBrushes.GreenBg, AppBrushes.GreenBorder, AppBrushes.Green);
        }

        private void UpdateSelectedCardUi()
        {
            var entry = _lstDrives.SelectedItem as DriveItemViewModel;
            if (entry == null)
            {
                _txtCardStatus.Text = "请插入已安装 Luminol 的 SD 卡（系统会自动核验各模块安装状态与版本号）。";
                _txtCardStatus.Foreground = AppBrushes.TextMuted;
                SetPill(_pillCleanSd, _txtPillCleanSd, "待插卡", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
                SetPill(_pillMenuKey, _txtPillMenuKey, "待插卡", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
                SetPill(_pillSfxLib, _txtPillSfxLib, "待插卡", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
                SetPill(_pillPoseRef, _txtPillPoseRef, "待插卡", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
                SetPill(_pillFocusCore, _txtPillFocusCore, "待插卡", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
                SetPill(_pillLut512, _txtPillLut512, "待插卡", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
                _btnOpenDir.IsEnabled = false;
                _btnImportAudio.IsEnabled = false;
                _btnImportPoses.IsEnabled = false;
                _btnImportRefs.IsEnabled = false;
                UpdateActionButtons();
                return;
            }

            _btnOpenDir.IsEnabled = true;
            _btnImportAudio.IsEnabled = true;
            _btnImportPoses.IsEnabled = true;
            _btnImportRefs.IsEnabled = true;

            UpdatePluginVersionPill(_pillCleanSd, _txtPillCleanSd,
                entry.CleanSdFileExists, entry.CleanSdInList, entry.CleanSdVer, entry.CleanSdCrc32,
                _cleanSdVer, _cleanSdCrc32);

            UpdatePluginVersionPill(_pillMenuKey, _txtPillMenuKey,
                entry.MenuKeyFileExists, entry.MenuKeyInList, entry.MenuKeyVer, entry.MenuKeyCrc32,
                _menuKeyVer, _menuKeyCrc32);

            UpdatePluginVersionPill(_pillSfxLib, _txtPillSfxLib,
                entry.SfxFileExists, entry.SfxInList, entry.SfxVer, entry.SfxCrc32,
                _sfxVer, _sfxCrc32);

            UpdatePluginVersionPill(_pillPoseRef, _txtPillPoseRef,
                entry.PoseFileExists, entry.PoseInList, entry.PoseVer, entry.PoseCrc32,
                _poseVer, _poseCrc32);
            if (entry.PoseFileExists && entry.PoseInList && !entry.HasPosePack && !entry.HasRefPack)
            {
                SetPill(_pillPoseRef, _txtPillPoseRef, "已装(缺图库)", AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
            }

            Version targetL1Ver = (entry.CoreSeries == 2 && _core350Bytes != null) ? _core350L1Ver : _coreL1Ver;
            if (entry.CoreSeries == 2 && _core350Bytes != null)
            {
                _txtSizeCore.Text = string.Format("  (已自动匹配 3.5.0 触摸版 · v{0} · {1:F1} KB)",
                    _core350L1Ver != null ? _core350L1Ver.ToString(3) : "1.0.0", _core350Bytes.Length / 1024.0);
            }
            else if (entry.CoreSeries == 1 && _coreBytes != null)
            {
                _txtSizeCore.Text = string.Format("  (已自动匹配 3.2.2 旧版 · v{0} · {1:F1} KB)",
                    _coreL1Ver != null ? _coreL1Ver.ToString(3) : "1.0.0", _coreBytes.Length / 1024.0);
            }

            if (entry.HasL1FocusCore)
            {
                if (entry.CoreL1Ver != null && targetL1Ver != null && entry.CoreL1Ver.CompareTo(targetL1Ver) < 0)
                {
                    SetPill(_pillFocusCore, _txtPillFocusCore,
                        string.Format("可升级 v{0} → v{1}", entry.CoreL1Ver.ToString(3), targetL1Ver.ToString(3)),
                        AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                }
                else
                {
                    string tag = entry.CoreSeries == 2 ? "3.5.0版 " : "3.2.2版 ";
                    string v = entry.CoreL1Ver != null ? ("v" + entry.CoreL1Ver.ToString(3)) : "";
                    SetPill(_pillFocusCore, _txtPillFocusCore,
                        tag + (entry.HasS5DkBak ? "已是最新 " : "已应用 ") + v,
                        AppBrushes.GreenBg, AppBrushes.GreenBorder, AppBrushes.Green);
                }
            }
            else if (entry.HasS5Dk)
            {
                if (entry.IsUnknownStockCore)
                {
                    SetPill(_pillFocusCore, _txtPillFocusCore, "未知原版(慎用)", AppBrushes.RedBg, AppBrushes.RedBorder, AppBrushes.Red);
                }
                else
                {
                    SetPill(_pillFocusCore, _txtPillFocusCore,
                        entry.CoreSeries == 2 ? "3.5.0 原版" : "3.2.2 原版",
                        AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                }
            }
            else
            {
                SetPill(_pillFocusCore, _txtPillFocusCore, "无核心", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
            }

            if (entry.Lut512Ver != null)
            {
                UpdatePluginVersionPill(_pillLut512, _txtPillLut512,
                    entry.Lut512FileExists, entry.Lut512InList, entry.Lut512Ver, entry.Lut512Crc32,
                    _lut512Ver, _lut512Crc32);
            }
            else if (entry.Lut512FileExists)
            {
                if (entry.Lut512Crc32 == 0x3391C700u)
                    SetPill(_pillLut512, _txtPillLut512, "3.5.0 原版(256)", AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                else if (entry.CoreSeries == 1)
                    SetPill(_pillLut512, _txtPillLut512, "3.2.2 不可用", AppBrushes.RedBg, AppBrushes.RedBorder, AppBrushes.Red);
                else
                    SetPill(_pillLut512, _txtPillLut512, "其他版(慎用)", AppBrushes.RedBg, AppBrushes.RedBorder, AppBrushes.Red);
            }
            else
            {
                SetPill(_pillLut512, _txtPillLut512, "未安装", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
            }

            if (entry.IsAbiMismatch)
            {
                _txtCardStatus.Text = string.Format("版本不匹配：{0}，本工具模块要求 Luminol ABI v{1}（部署将弹窗警告）。",
                    entry.CoreDetail, _pluginAbiMajor);
                _txtCardStatus.Foreground = AppBrushes.Red;
            }
            else if (entry.IsCompatible)
            {
                string packHint = (entry.HasPosePack || entry.HasRefPack)
                    ? string.Format(" · 图库: {0}{1}", entry.HasPosePack ? "动作库✓ " : "", entry.HasRefPack ? "参考照✓" : "")
                    : "";
                _txtCardStatus.Text = string.Format("已识别：{0}（ABI v{1}）— 模块 1~4 通用适配，模块 5 自动匹配核心{2}",
                    entry.CoreSeriesLabel, _pluginAbiMajor, packHint);
                _txtCardStatus.Foreground = AppBrushes.Green;
            }
            else
            {
                _txtCardStatus.Text = "未检测到 S5_DK.BIN，部署前将弹出确认框，请核实是否选对 SD 卡。";
                _txtCardStatus.Foreground = AppBrushes.Amber;
            }

            UpdateActionButtons();
        }

        private int GetCheckedCount()
        {
            int n = 0;
            if (_chkCleanSd.IsChecked == true) n++;
            if (_chkMenuKey.IsChecked == true) n++;
            if (_chkSfxLib.IsChecked == true) n++;
            if (_chkPoseRef.IsChecked == true) n++;
            if (_chkFocusCore.IsChecked == true) n++;
            if (_chkLut512.IsChecked == true) n++;
            return n;
        }

        private void UpdateActionButtons()
        {
            var entry = _lstDrives.SelectedItem as DriveItemViewModel;
            int cnt = GetCheckedCount();
            if (entry == null || cnt == 0)
            {
                _btnDeploy.IsEnabled = false;
                _btnUninstall.IsEnabled = false;
                _btnDeploy.Content = cnt == 0 ? "请至少勾选 1 个功能" : "一键安装勾选功能到 SD 卡";
                return;
            }

            _btnDeploy.IsEnabled = true;
            _btnUninstall.IsEnabled = true;
            if (entry.Lut512Ver != null)
            {
                UpdatePluginVersionPill(_pillLut512, _txtPillLut512,
                    entry.Lut512FileExists, entry.Lut512InList, entry.Lut512Ver, entry.Lut512Crc32,
                    _lut512Ver, _lut512Crc32);
            }
            else if (entry.Lut512FileExists)
            {
                if (entry.Lut512Crc32 == 0x3391C700u)
                    SetPill(_pillLut512, _txtPillLut512, "3.5.0 原版(256)", AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                else if (entry.CoreSeries == 1)
                    SetPill(_pillLut512, _txtPillLut512, "3.2.2 不可用", AppBrushes.RedBg, AppBrushes.RedBorder, AppBrushes.Red);
                else
                    SetPill(_pillLut512, _txtPillLut512, "其他版(慎用)", AppBrushes.RedBg, AppBrushes.RedBorder, AppBrushes.Red);
            }
            else
            {
                SetPill(_pillLut512, _txtPillLut512, "未安装", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
            }

            if (entry.IsAbiMismatch)
                _btnDeploy.Content = string.Format("版本不兼容 · 强制安装（{0} 项）到 {1}", cnt, entry.RootPath);
            else
                _btnDeploy.Content = string.Format("一键安装勾选功能（{0} 项）到 {1}", cnt, entry.RootPath);
        }

        private DriveItemViewModel GetValidatedDrive()
        {
            var entry = _lstDrives.SelectedItem as DriveItemViewModel;
            if (entry == null) return null;

            var di = new DriveInfo(entry.RootPath);
            if (di.DriveType != DriveType.Removable || !di.IsReady)
            {
                MessageBox.Show(_win, "安全拦截：目标盘符不是已就绪的可移动磁盘，已中止操作！", "安全拦截",
                    MessageBoxButton.OK, MessageBoxImage.Warning);
                RefreshDrives(false);
                return null;
            }
            return entry;
        }

        private void OpenSelectedDrive()
        {
            var entry = _lstDrives.SelectedItem as DriveItemViewModel;
            if (entry == null) return;
            try
            {
                string mods = Path.Combine(entry.RootPath, "MODS");
                Process.Start("explorer.exe", Directory.Exists(mods) ? mods : entry.RootPath);
            }
            catch (Exception ex)
            {
                AppendLog("错误", "无法打开目录：" + ex.Message, AppBrushes.Red);
            }
        }

        private List<OnlineSoundItem> _cachedOnlineSounds;

        private void ShowOnlineSoundLibrary()
        {
            var dlg = (Window)XamlReader.Parse(OnlineSoundWindowXaml);
            dlg.Owner = _win;
            if (_appIcon != null) dlg.Icon = _appIcon;
            dlg.SourceInitialized += (s, e) => NativeMethods.ApplyDarkTitleBar(dlg);

            var lst = (ListBox)dlg.FindName("LstOnlineSounds");
            var txtEmpty = (TextBlock)dlg.FindName("TxtOnlineEmpty");
            var txtCount = (TextBlock)dlg.FindName("TxtOnlineCount");
            var cmbCat = (ComboBox)dlg.FindName("CmbCategory");
            var txtSearch = (TextBox)dlg.FindName("TxtSearchSound");
            var btnRefresh = (Button)dlg.FindName("BtnOnlineRefresh");
            var btnSite = (Button)dlg.FindName("BtnOpenSourceSite");
            var btnSelAll = (Button)dlg.FindName("BtnSelAllOnline");
            var btnClrAll = (Button)dlg.FindName("BtnClrAllOnline");
            var btnImport = (Button)dlg.FindName("BtnOnlineImport");

            var viewItems = new ObservableCollection<OnlineSoundItem>();
            lst.ItemsSource = viewItems;
            SoundPlayer activePlayer = null;

            Action updateImportBtn = () =>
            {
                int sel = _cachedOnlineSounds != null ? _cachedOnlineSounds.Count(x => x.IsChecked) : 0;
                var drv = _lstDrives.SelectedItem as DriveItemViewModel;
                if (drv == null)
                {
                    btnImport.IsEnabled = false;
                    btnImport.Content = sel > 0 ? string.Format("请先插入 SD 卡（已选 {0} 个）", sel) : "请先插入 SD 卡后导入";
                }
                else
                {
                    btnImport.IsEnabled = sel > 0;
                    btnImport.Content = sel > 0
                        ? string.Format("下载并导入已勾选 ({0}) 到 {1}", sel, drv.RootPath)
                        : "请勾选要导入的音效";
                }
            };

            Action applyFilter = () =>
            {
                viewItems.Clear();
                if (_cachedOnlineSounds == null) return;
                string cat = (cmbCat.SelectedItem as ComboBoxItem) != null ? ((ComboBoxItem)cmbCat.SelectedItem).Content.ToString() : "全部分类";
                string kw = (txtSearch.Text ?? "").Trim();
                foreach (var it in _cachedOnlineSounds)
                {
                    if (cat != "全部分类" && !string.Equals(it.Category, cat, StringComparison.OrdinalIgnoreCase))
                        continue;
                    if (kw.Length > 0 &&
                        it.Title.IndexOf(kw, StringComparison.OrdinalIgnoreCase) < 0 &&
                        it.Author.IndexOf(kw, StringComparison.OrdinalIgnoreCase) < 0 &&
                        it.Category.IndexOf(kw, StringComparison.OrdinalIgnoreCase) < 0)
                        continue;
                    viewItems.Add(it);
                }
                txtCount.Text = string.Format("共 {0} 款（当前显示 {1}）", _cachedOnlineSounds.Count, viewItems.Count);
                txtEmpty.Visibility = viewItems.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
                if (viewItems.Count == 0) txtEmpty.Text = "没有匹配的音效";
                updateImportBtn();
            };

            Action<bool> loadCatalog = (forceReload) =>
            {
                if (!forceReload && _cachedOnlineSounds != null && _cachedOnlineSounds.Count > 0)
                {
                    applyFilter();
                    return;
                }
                btnRefresh.IsEnabled = false;
                txtEmpty.Visibility = Visibility.Visible;
                txtEmpty.Text = "正在从索尼云创社区拉取音效列表...";
                txtCount.Text = "拉取中...";
                viewItems.Clear();

                ThreadPool.QueueUserWorkItem(_ =>
                {
                    string err;
                    var fetched = OnlineSoundApi.FetchAllSounds(out err);
                    dlg.Dispatcher.BeginInvoke(new Action(() =>
                    {
                        btnRefresh.IsEnabled = true;
                        if (fetched == null)
                        {
                            txtEmpty.Visibility = Visibility.Visible;
                            txtEmpty.Text = err ?? "拉取失败，请检查网络或代理设置后重试";
                            txtCount.Text = "拉取失败";
                            return;
                        }
                        foreach (var it in fetched)
                            it.PropertyChanged += (ps, pe) => { if (pe.PropertyName == "IsChecked") updateImportBtn(); };
                        _cachedOnlineSounds = fetched;
                        applyFilter();
                    }));
                });
            };

            // 监听列表内「试听」按钮点击
            lst.AddHandler(Button.ClickEvent, new RoutedEventHandler((s, e) =>
            {
                var btn = e.OriginalSource as Button;
                if (btn == null) return;
                var item = btn.Tag as OnlineSoundItem;
                if (item == null) return;

                item.PlayBtnText = "加载...";
                ThreadPool.QueueUserWorkItem(_ =>
                {
                    try
                    {
                        byte[] wav = item.CachedWav;
                        if (wav == null)
                        {
                            wav = OnlineSoundApi.DownloadWav(item.PreviewUrl);
                            item.CachedWav = wav;
                        }
                        dlg.Dispatcher.BeginInvoke(new Action(() =>
                        {
                            try
                            {
                                if (activePlayer != null) { activePlayer.Stop(); activePlayer.Dispose(); }
                                activePlayer = new SoundPlayer(new MemoryStream(wav));
                                activePlayer.Play();
                                item.PlayBtnText = "试听";
                            }
                            catch
                            {
                                item.PlayBtnText = "失败";
                            }
                        }));
                    }
                    catch
                    {
                        dlg.Dispatcher.BeginInvoke(new Action(() => { item.PlayBtnText = "失败"; }));
                    }
                });
            }));

            cmbCat.SelectionChanged += (s, e) => applyFilter();
            txtSearch.TextChanged += (s, e) => applyFilter();
            btnRefresh.Click += (s, e) => loadCatalog(true);
            btnSite.Click += (s, e) => { try { Process.Start(OnlineSoundApi.SOUNDS_PAGE_URL); } catch { } };
            btnSelAll.Click += (s, e) => { foreach (var it in viewItems) it.IsChecked = true; updateImportBtn(); };
            btnClrAll.Click += (s, e) => { foreach (var it in viewItems) it.IsChecked = false; updateImportBtn(); };

            btnImport.Click += (s, e) =>
            {
                var drv = GetValidatedDrive();
                if (drv == null || _cachedOnlineSounds == null) return;
                var chosen = _cachedOnlineSounds.Where(x => x.IsChecked).ToList();
                if (chosen.Count == 0) return;

                btnImport.IsEnabled = false;
                btnImport.Content = "正在下载并导入...";

                ThreadPool.QueueUserWorkItem(_ =>
                {
                    string sfxDir = Path.Combine(drv.RootPath, "SFX");
                    string namesTxt = Path.Combine(sfxDir, "NAMES.TXT");
                    Directory.CreateDirectory(sfxDir);

                    var nameMap = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
                    var orderedKeys = new List<string>();
                    if (File.Exists(namesTxt))
                    {
                        foreach (string rawLine in File.ReadAllLines(namesTxt, Encoding.UTF8))
                        {
                            string line = rawLine.Trim();
                            if (line.Length == 0 || line.StartsWith("#")) continue;
                            int eq = line.IndexOf('=');
                            if (eq <= 0 || eq + 1 >= line.Length) continue;
                            string k = line.Substring(0, eq).Trim().ToUpperInvariant();
                            string v = line.Substring(eq + 1).Trim();
                            if (!nameMap.ContainsKey(k)) orderedKeys.Add(k);
                            nameMap[k] = v;
                        }
                    }

                    int okCnt = 0, failCnt = 0;
                    var summary = new List<string>();

                    foreach (var item in chosen)
                    {
                        try
                        {
                            byte[] raw = item.CachedWav ?? OnlineSoundApi.DownloadWav(item.PreviewUrl);
                            item.CachedWav = raw;
                            bool trimmed;
                            string err;
                            byte[] safeWav = WavImporter.ConvertToSafe16BitMonoWavBytes(raw, out trimmed, out err);
                            if (safeWav == null)
                            {
                                failCnt++;
                                summary.Add(string.Format("✗ {0}（{1}）", item.Title, err));
                                continue;
                            }

                            string title = WavImporter.SanitizeCameraTitle(item.Title);
                            string shortName = null;
                            foreach (var kv in nameMap)
                            {
                                if (kv.Value.Equals(title, StringComparison.OrdinalIgnoreCase))
                                {
                                    shortName = kv.Key;
                                    break;
                                }
                            }
                            if (shortName == null)
                            {
                                for (int idx = 1; idx <= 999; idx++)
                                {
                                    string cand = idx < 100 ? string.Format("S{0:D2}.WAV", idx) : string.Format("S{0:D3}.WAV", idx);
                                    if (!File.Exists(Path.Combine(sfxDir, cand)) && !nameMap.ContainsKey(cand))
                                    {
                                        shortName = cand;
                                        break;
                                    }
                                }
                            }
                            if (shortName == null) { failCnt++; continue; }

                            File.WriteAllBytes(Path.Combine(sfxDir, shortName), safeWav);
                            if (!nameMap.ContainsKey(shortName)) orderedKeys.Add(shortName);
                            nameMap[shortName] = title;
                            okCnt++;
                            summary.Add(string.Format("✓ {0} → SFX\\{1}", title, shortName));
                        }
                        catch (Exception ex)
                        {
                            failCnt++;
                            summary.Add(string.Format("✗ {0}（{1}）", item.Title, ex.Message));
                        }
                    }

                    if (okCnt > 0)
                    {
                        var sb = new StringBuilder();
                        sb.AppendLine("# Luminol SFX 音频库中文显示名映射（UTF-8）");
                        foreach (string k in orderedKeys)
                            if (nameMap.ContainsKey(k)) sb.AppendFormat("{0}={1}\r\n", k, nameMap[k]);
                        File.WriteAllText(namesTxt, sb.ToString(), new UTF8Encoding(false));
                    }

                    dlg.Dispatcher.BeginInvoke(new Action(() =>
                    {
                        updateImportBtn();
                        AppendLog("音效库", string.Format("从在线社区成功导入 {0} 个音效到 {1}SFX\\（失败 {2} 个）。", okCnt, drv.RootPath, failCnt),
                            okCnt > 0 ? AppBrushes.Green : AppBrushes.Amber);
                        string preview = string.Join("\n", summary.Take(12));
                        if (summary.Count > 12) preview += string.Format("\n... 以及其余 {0} 个", summary.Count - 12);
                        MessageBox.Show(
                            dlg,
                            string.Format("导入完成：成功 {0} 个，失败 {1} 个。\n\n{2}\n\n插卡开机进入 Luminol → 提示音 → 音效替换，直接选择「目标项目」与「备选音效」试听并保存生效！",
                                okCnt, failCnt, preview),
                            "在线音效导入完成",
                            MessageBoxButton.OK, okCnt > 0 ? MessageBoxImage.Information : MessageBoxImage.Warning);
                    }));
                });
            };

            dlg.Closed += (s, e) => { if (activePlayer != null) { activePlayer.Stop(); activePlayer.Dispose(); } };
            loadCatalog(false);
            dlg.ShowDialog();
        }

        private void BatchImportAudio()
        {
            var entry = GetValidatedDrive();
            if (entry == null) return;

            var ofd = new OpenFileDialog
            {
                Title = "批量选择要导入到 SD 卡 SFX 音频库的 WAV 文件（支持中文文件名多选）",
                Filter = "WAV 音频文件 (*.wav)|*.wav|所有文件 (*.*)|*.*",
                Multiselect = true
            };
            if (ofd.ShowDialog(_win) != true || ofd.FileNames == null || ofd.FileNames.Length == 0)
                return;

            string sfxDir = Path.Combine(entry.RootPath, "SFX");
            string namesTxt = Path.Combine(sfxDir, "NAMES.TXT");
            Directory.CreateDirectory(sfxDir);

            // 读取已有 NAMES.TXT 映射（SHORTNAME.WAV -> 中文名）
            var nameMap = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            var orderedKeys = new List<string>();
            if (File.Exists(namesTxt))
            {
                foreach (string rawLine in File.ReadAllLines(namesTxt, Encoding.UTF8))
                {
                    string line = rawLine.Trim();
                    if (line.Length == 0 || line.StartsWith("#")) continue;
                    int eq = line.IndexOf('=');
                    if (eq <= 0 || eq + 1 >= line.Length) continue;
                    string k = line.Substring(0, eq).Trim().ToUpperInvariant();
                    string v = line.Substring(eq + 1).Trim();
                    if (!nameMap.ContainsKey(k)) orderedKeys.Add(k);
                    nameMap[k] = v;
                }
            }

            int okCnt = 0, failCnt = 0;
            var summary = new List<string>();

            foreach (string srcPath in ofd.FileNames)
            {
                string origFile = Path.GetFileName(srcPath);
                string origStem = Path.GetFileNameWithoutExtension(srcPath).Trim();
                if (string.IsNullOrEmpty(origStem)) origStem = "AUDIO";
                string displayTitle = WavImporter.SanitizeCameraTitle(origStem);

                bool trimmed;
                string err;
                byte[] wavBytes = WavImporter.ConvertToSafe16BitMonoWav(srcPath, out trimmed, out err);
                if (wavBytes == null)
                {
                    failCnt++;
                    AppendLog("跳过", string.Format("{0} 导入失败：{1}", origFile, err), AppBrushes.Red);
                    summary.Add(string.Format("✗ {0}（{1}）", origFile, err));
                    continue;
                }

                // 决定 8.3 短文件名
                string shortName = null;
                if (WavImporter.IsValid83Stem(origStem))
                {
                    shortName = origStem.ToUpperInvariant() + ".WAV";
                }
                else
                {
                    // 如果已有同名中文映射，复用原短名避免重复堆积
                    foreach (var kv in nameMap)
                    {
                        if (kv.Value.Equals(displayTitle, StringComparison.OrdinalIgnoreCase))
                        {
                            shortName = kv.Key;
                            break;
                        }
                    }
                    if (shortName == null)
                    {
                        for (int idx = 1; idx <= 999; idx++)
                        {
                            string cand = string.Format("S{0:D2}.WAV", idx);
                            if (idx >= 100) cand = string.Format("S{0:D3}.WAV", idx);
                            if (!File.Exists(Path.Combine(sfxDir, cand)) && !nameMap.ContainsKey(cand))
                            {
                                shortName = cand;
                                break;
                            }
                        }
                    }
                }

                if (shortName == null)
                {
                    failCnt++;
                    AppendLog("跳过", origFile + "：SFX 目录短名槽位已满", AppBrushes.Red);
                    continue;
                }

                try
                {
                    File.WriteAllBytes(Path.Combine(sfxDir, shortName), wavBytes);
                    if (!nameMap.ContainsKey(shortName)) orderedKeys.Add(shortName);
                    nameMap[shortName] = displayTitle;
                    okCnt++;
                    string trimNote = trimmed ? " [已自动截短至2.95s]" : "";
                    AppendLog("导入", string.Format("{0} → SFX\\{1}（显示名：{2}）{3}", origFile, shortName, displayTitle, trimNote), AppBrushes.Green);
                    summary.Add(string.Format("✓ {0} → {1}（机内显示：{2}）{3}", origFile, shortName, displayTitle, trimNote));
                }
                catch (Exception ex)
                {
                    failCnt++;
                    AppendLog("错误", string.Format("{0} 写入失败：{1}", origFile, ex.Message), AppBrushes.Red);
                }
            }

            if (okCnt > 0)
            {
                var sb = new StringBuilder();
                sb.AppendLine("# Luminol SFX 音频库中文显示名映射（UTF-8）");
                foreach (string k in orderedKeys)
                {
                    if (nameMap.ContainsKey(k))
                        sb.AppendFormat("{0}={1}\r\n", k, nameMap[k]);
                }
                File.WriteAllText(namesTxt, sb.ToString(), new UTF8Encoding(false));
                AppendLog("完成", string.Format("已更新 SFX\\NAMES.TXT，共成功导入 {0} 个音频{1}。",
                    okCnt, failCnt > 0 ? string.Format("（跳过 {0} 个）", failCnt) : ""), AppBrushes.Green);
            }

            string previewText = string.Join("\n", summary.Take(12));
            if (summary.Count > 12) previewText += string.Format("\n... 以及其余 {0} 个文件", summary.Count - 12);

            MessageBox.Show(
                _win,
                string.Format(
                    "批量导入完成：成功 {0} 个，失败 {1} 个。\n\n{2}\n\n" +
                    "插卡开机后，进入 Luminol → 提示音 → 音效替换，直接选择「目标项目」与「备选音效」试听并保存生效！",
                    okCnt, failCnt, previewText),
                "音频批量导入结果",
                MessageBoxButton.OK,
                okCnt > 0 ? MessageBoxImage.Information : MessageBoxImage.Warning);
        }

        private void OnFilesDroppedOnWindow(string[] paths)
        {
            if (paths == null || paths.Length == 0) return;
            PosePackHelper.PosePackInfo poseInfo = null;
            string lastErr = null;
            foreach (string p in paths)
            {
                if (PosePackHelper.TryResolveAnySource(p, out poseInfo, out lastErr))
                    break;
            }
            if (poseInfo == null)
            {
                AppendLog("提示", "拖入的项目不是动作库压缩包(.zip)或动作库目录（若需打包参考照片请点「打包参考照片」按钮）。", AppBrushes.Amber);
                return;
            }
            var entry = GetValidatedDrive();
            if (entry == null) return;

            string srcKind = poseInfo.IsZip ? "ZIP 压缩包（自动解压）" : "动作库目录";
            var ans = MessageBox.Show(
                _win,
                string.Format("识别到拖入的动作线稿图库（{0}）：\n{1}\n\n• 规模：{2} 分类 / {3} 款动作（{4} 个 PAK）\n• 目标：{5}POSES\\\n\n是否立即写入到 SD 卡？",
                    srcKind, poseInfo.SourcePath, poseInfo.NumCats, poseInfo.NumPoses, poseInfo.PakCount, entry.RootPath),
                "拖入写入动作图库",
                MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.Yes);
            if (ans == MessageBoxResult.Yes)
                ExecutePosePackInstall(poseInfo, entry);
        }

        private void ExecutePosePackInstall(PosePackHelper.PosePackInfo info, DriveItemViewModel entry)
        {
            try
            {
                long totalBytes;
                int pakCnt;
                bool copiedDemoRefs;
                PosePackHelper.InstallToSd(info, entry.RootPath, out totalBytes, out pakCnt, out copiedDemoRefs);

                string dstPoseDir = Path.Combine(entry.RootPath, "POSES");
                string modeTag = info.IsZip ? "ZIP 自动解压写入" : "目录复制写入";
                AppendLog("动作库", string.Format("[{0}] 已写入 {1} 分类 / {2} 款动作（{3} 个 PAK，共 {4:F1} MB）到 {5}{6}",
                    modeTag, info.NumCats, info.NumPoses, pakCnt, totalBytes / (1024.0 * 1024.0), dstPoseDir,
                    copiedDemoRefs ? "，并附带写入默认参考照示例" : ""), AppBrushes.Green);
                RefreshDrives(false);

                MessageBox.Show(
                    _win,
                    string.Format("动作线稿图库写入成功！（{0}）\n\n• 来源：{1}\n• 目标：{2}\n• 规模：{3} 分类 / {4} 张动作（{5} 个 PAK · {6:F1} MB）{7}\n\n" +
                        "请确保同时勾选并安装了第 4 项「取景动作线稿与参考图小窗（pose.s5p）」。",
                        modeTag, info.SourcePath, dstPoseDir, info.NumCats, info.NumPoses, pakCnt, totalBytes / (1024.0 * 1024.0),
                        copiedDemoRefs ? "\n• 已自动附带写入 6 张示例彩色参考图到 REFS\\（随时可用「打包参考照片」替换为自己的照片）" : ""),
                    "动作图库写入完成",
                    MessageBoxButton.OK, MessageBoxImage.Information);
            }
            catch (Exception ex)
            {
                AppendLog("错误", "动作图库写入失败：" + ex.Message, AppBrushes.Red);
                MessageBox.Show(_win, "动作图库写入失败：\n" + ex.Message, "错误", MessageBoxButton.OK, MessageBoxImage.Error);
            }
        }

        private void ImportPosePackToSd()
        {
            var entry = GetValidatedDrive();
            if (entry == null) return;

            PosePackHelper.PosePackInfo info = PosePackHelper.FindDefaultSource();
            if (info != null)
            {
                string kindText = info.IsZip ? "压缩包 (ZIP · 自动解压)" : "本地目录";
                var useDef = MessageBox.Show(
                    _win,
                    string.Format("自动检测到动作线稿图库 [{0}]：\n{1}\n• 规模：{2} 分类 / {3} 款动作（{4} 个 PAK）\n\n点击「是」直接写入到 {5}POSES\\；\n点击「否」手动选择其他 .zip 压缩包或其他目录导入。",
                        kindText, info.SourcePath, info.NumCats, info.NumPoses, info.PakCount, entry.RootPath),
                    "写入透明动作线稿图库（POSES）",
                    MessageBoxButton.YesNoCancel, MessageBoxImage.Question, MessageBoxResult.Yes);
                if (useDef == MessageBoxResult.Cancel) return;
                if (useDef == MessageBoxResult.No) info = null;
            }

            if (info == null)
            {
                var ofd = new OpenFileDialog
                {
                    Title = "选择动作库压缩包 (.zip) 或其他目录中的 INDEX.BIN / CAT*.PAK",
                    Filter = "动作库压缩包或目录索引 (*.zip;INDEX.BIN;*.PAK)|*.zip;INDEX.BIN;*.PAK|ZIP 压缩包 (*.zip)|*.zip|动作图库索引 (INDEX.BIN)|INDEX.BIN|所有文件 (*.*)|*.*",
                    Multiselect = false
                };
                if (ofd.ShowDialog(_win) != true) return;

                string err;
                if (!PosePackHelper.TryResolveAnySource(ofd.FileName, out info, out err))
                {
                    MessageBox.Show(_win,
                        "所选文件无法识别为有效动作库：\n" + err +
                        "\n\n提示：\n• 支持直接选择 .zip 动作库压缩包（任意子目录层级均可自动解压）\n• 或进入已解压目录选择其中的 INDEX.BIN / 任意 CAT*.PAK 文件\n• 也可直接将 .zip 或整个 POSES/LUMIX 文件夹拖入工具箱窗口。",
                        "动作库校验失败", MessageBoxButton.OK, MessageBoxImage.Warning);
                    return;
                }
            }

            ExecutePosePackInstall(info, entry);
        }

        private void BatchImportRefPhotos()
        {
            var entry = GetValidatedDrive();
            if (entry == null) return;

            var ofd = new OpenFileDialog
            {
                Title = "多选本地彩色参考照片（JPG/PNG/BMP），自动缩放到 1/6 屏幕并打包写入 REFS.PAK",
                Filter = "常见图片 (*.jpg;*.jpeg;*.png;*.bmp)|*.jpg;*.jpeg;*.png;*.bmp|所有文件 (*.*)|*.*",
                Multiselect = true
            };
            if (ofd.ShowDialog(_win) != true || ofd.FileNames == null || ofd.FileNames.Length == 0)
                return;

            string refsDir = Path.Combine(entry.RootPath, "REFS");
            var entries = new List<RefPhotoPacker.RefEntry>();
            if (File.Exists(Path.Combine(refsDir, "INDEX.BIN")) && File.Exists(Path.Combine(refsDir, "REFS.PAK")))
            {
                var existing = RefPhotoPacker.LoadExisting(refsDir);
                if (existing.Count > 0)
                {
                    var mode = MessageBox.Show(
                        _win,
                        string.Format("检测到 SD 卡已有 {0} 张参考照片。\n\n点击「是」追加新照片到现有列表后面；\n点击「否」清空旧参考图并用本次选择的新照片替换。",
                            existing.Count),
                        "选择导入方式（追加 / 替换）",
                        MessageBoxButton.YesNoCancel, MessageBoxImage.Question, MessageBoxResult.Yes);
                    if (mode == MessageBoxResult.Cancel) return;
                    if (mode == MessageBoxResult.Yes) entries.AddRange(existing);
                }
            }

            int okCnt = 0, failCnt = 0;
            var summary = new List<string>();
            foreach (string file in ofd.FileNames)
            {
                if (entries.Count >= 256)
                {
                    failCnt++;
                    summary.Add("✗ 已达上限 256 张，跳过：" + Path.GetFileName(file));
                    continue;
                }
                string err;
                var converted = RefPhotoPacker.ConvertImageFile(file, out err);
                if (converted == null)
                {
                    failCnt++;
                    AppendLog("跳过", string.Format("{0} 打包失败：{1}", Path.GetFileName(file), err), AppBrushes.Red);
                    summary.Add(string.Format("✗ {0}（{1}）", Path.GetFileName(file), err));
                    continue;
                }
                entries.Add(converted);
                okCnt++;
                summary.Add(string.Format("✓ {0} → {1}×{2}", converted.Title, converted.Width, converted.Height));
            }

            if (okCnt == 0)
            {
                MessageBox.Show(_win, "没有成功转换任何图片：\n\n" + string.Join("\n", summary.Take(10)), "打包失败",
                    MessageBoxButton.OK, MessageBoxImage.Warning);
                return;
            }

            try
            {
                RefPhotoPacker.SavePack(refsDir, entries);
                AppendLog("参考图", string.Format("已打包写入 {0} 张参考照到 {1}\\REFS.PAK（本次新增 {2} 张，跳过 {3} 张）。",
                    entries.Count, refsDir, okCnt, failCnt), AppBrushes.Green);
                RefreshDrives(false);

                string preview = string.Join("\n", summary.Take(12));
                if (summary.Count > 12) preview += string.Format("\n... 以及其余 {0} 张", summary.Count - 12);
                MessageBox.Show(
                    _win,
                    string.Format("彩色参考照片小窗图库已写入成功！\n\n• 目录：{0}\n• 卡内总数：{1} 张（本次新增 {2}，失败 {3}）\n\n{4}\n\n" +
                        "插卡开机后在取景页按 DISP+Q 或点击底部触控浮标开启「彩色参考图小窗」：轻点小窗切图，按住拖动即可任意摆放位置，旋转机身自动切换横竖屏！",
                        refsDir, entries.Count, okCnt, failCnt, preview),
                    "参考照片打包完成",
                    MessageBoxButton.OK, MessageBoxImage.Information);
            }
            catch (Exception ex)
            {
                AppendLog("错误", "写入 REFS.PAK 失败：" + ex.Message, AppBrushes.Red);
                MessageBox.Show(_win, "写入 REFS.PAK 失败：\n" + ex.Message, "错误", MessageBoxButton.OK, MessageBoxImage.Error);
            }
        }

        private void ShowAboutDialog()
        {
            var about = (Window)XamlReader.Parse(AboutWindowXaml);
            about.Owner = _win;
            if (_appIcon != null) about.Icon = _appIcon;
            about.SourceInitialized += (s, e) => NativeMethods.ApplyDarkTitleBar(about);

            var aboutTitle = (TextBlock)about.FindName("TxtAboutTitle");
            if (aboutTitle != null) aboutTitle.Text = "LUMIX S5 Luminol 增强插件工具箱  v" + UpdateChecker.APP_VERSION_STR;

            var meta = (TextBlock)about.FindName("TxtAboutMeta");
            meta.Text = string.Format(
                "适配机型：Panasonic LUMIX DC-S5 / DC-S5D（固件 V2.90 · Luminol ABI v{0}）\n" +
                "内置模块（含 S5VER1 内嵌版本号，支持自动升级校验）：\n" +
                "  • cleansd.s5p — 安全清卡插件 v{1}（{2:N0} 字节）\n" +
                "  • menukey.s5p — Luminol 菜单快捷键插件 v{3}（{4:N0} 字节）\n" +
                "  • sfx.s5p — 机内中文音效库与重构菜单 v{5}（{6:N0} 字节）\n" +
                "  • pose.s5p — 取景动作线稿与参考小窗（重力横竖屏+触控拖动）v{7}（{8:N0} 字节）\n" +
                "  • S5_DK.BIN (3.2.2/3.5.0 双版) — 左侧栏焦点优化核心（v{9}/{10}）\n" +
                "  • lut17_512.s5p — LUT 512 上限扩容版（仅 3.5.0 · v{11} · {12:N0} 字节）",
                _pluginAbiMajor,
                _cleanSdVer != null ? _cleanSdVer.ToString(3) : "?",
                _cleanSdBytes != null ? _cleanSdBytes.Length : 0,
                _menuKeyVer != null ? _menuKeyVer.ToString(3) : "?",
                _menuKeyBytes != null ? _menuKeyBytes.Length : 0,
                _sfxVer != null ? _sfxVer.ToString(3) : "?",
                _sfxBytes != null ? _sfxBytes.Length : 0,
                _poseVer != null ? _poseVer.ToString(3) : "?",
                _poseBytes != null ? _poseBytes.Length : 0,
                _coreL1Ver != null ? _coreL1Ver.ToString(3) : "?",
                _core350L1Ver != null ? _core350L1Ver.ToString(3) : "?",
                _lut512Ver != null ? _lut512Ver.ToString(3) : "?",
                _lut512Bytes != null ? _lut512Bytes.Length : 0);

            var btnAuthorGh = (Button)about.FindName("BtnOpenAuthorGitHub");
            btnAuthorGh.Click += (s, e) => { try { Process.Start(UpdateChecker.REPO_URL); } catch { } };

            var btnGh = (Button)about.FindName("BtnOpenGitHub");
            btnGh.Click += (s, e) => { try { Process.Start("https://github.com/LumiMod/Luminol"); } catch { } };

            var btnClose = (Button)about.FindName("BtnCloseAbout");
            btnClose.Click += (s, e) => about.Close();

            about.ShowDialog();
        }

        private void OnCheckUpdateClicked()
        {
            if (_downloadingUpdate) return;
            if (_latestRelease != null && _latestRelease.ParsedVersion > UpdateChecker.AppVersion)
            {
                PromptInstallUpdate(_latestRelease);
                return;
            }
            StartUpdateCheck(false);
        }

        private void StartUpdateCheck(bool silent)
        {
            if (_checkingUpdate || _downloadingUpdate) return;
            _checkingUpdate = true;

            if (!silent)
            {
                _btnCheckUpdate.IsEnabled = false;
                _btnCheckUpdate.Content = "检查中...";
                AppendLog("更新", "正在连接 GitHub Releases 检查最新版本...", AppBrushes.Amber);
            }

            ThreadPool.QueueUserWorkItem(_ =>
            {
                string err;
                ReleaseInfo rel = UpdateChecker.FetchLatest(out err);
                _win.Dispatcher.BeginInvoke(new Action(() =>
                {
                    _checkingUpdate = false;
                    _btnCheckUpdate.IsEnabled = true;

                    if (rel == null)
                    {
                        _btnCheckUpdate.Content = "检查更新";
                        if (!silent)
                        {
                            AppendLog("更新", err ?? "检查更新失败", AppBrushes.Amber);
                            var open = MessageBox.Show(
                                _win,
                                "检查更新未成功：\n" + (err ?? "未知网络错误") + "\n\n是否直接在浏览器打开 GitHub Releases 页面查看？",
                                "检查更新",
                                MessageBoxButton.YesNo, MessageBoxImage.Information, MessageBoxResult.No);
                            if (open == MessageBoxResult.Yes)
                            {
                                try { Process.Start(UpdateChecker.RELEASES_PAGE); } catch { }
                            }
                        }
                        return;
                    }

                    _latestRelease = rel;
                    if (rel.ParsedVersion > UpdateChecker.AppVersion)
                    {
                        _btnCheckUpdate.Content = "发现新版 " + rel.TagName;
                        _btnCheckUpdate.Foreground = AppBrushes.Amber;
                        _btnCheckUpdate.BorderBrush = AppBrushes.AmberBorder;
                        AppendLog("更新", string.Format("发现新版本 {0}（当前 v{1}），点击右上角按钮即可一键更新。",
                            rel.TagName, UpdateChecker.APP_VERSION_STR), AppBrushes.Amber);
                        if (!silent) PromptInstallUpdate(rel);
                    }
                    else
                    {
                        _btnCheckUpdate.Content = "已是最新";
                        if (!silent)
                        {
                            AppendLog("更新", string.Format("当前已是最新版本（v{0}）。", UpdateChecker.APP_VERSION_STR), AppBrushes.Green);
                            MessageBox.Show(
                                _win,
                                string.Format("当前版本 v{0} 已是最新（GitHub 最新：{1}）。", UpdateChecker.APP_VERSION_STR, rel.TagName),
                                "已是最新版本",
                                MessageBoxButton.OK, MessageBoxImage.Information);
                        }
                    }
                }));
            });
        }

        private void PromptInstallUpdate(ReleaseInfo rel)
        {
            string notes = string.IsNullOrWhiteSpace(rel.Body) ? "（无更新日志）" : rel.Body.Trim();
            if (notes.Length > 420) notes = notes.Substring(0, 420) + "...";

            bool canDirectDownload = !string.IsNullOrEmpty(rel.ExeDownloadUrl);
            string msg = string.Format(
                "发现新版本：{0}（当前版本：v{1}）\n\n" +
                "更新说明：\n{2}\n\n" +
                (canDirectDownload
                    ? "是否立即自动下载新版程序并替换重启？\n（若下载失败可回退到浏览器手动下载）"
                    : "该版本未附带 .exe 直链，是否在浏览器打开 GitHub Release 页面手动下载？"),
                rel.TagName, UpdateChecker.APP_VERSION_STR, notes);

            var res = MessageBox.Show(_win, msg, "发现新版本 " + rel.TagName,
                MessageBoxButton.YesNo, MessageBoxImage.Information, MessageBoxResult.Yes);
            if (res != MessageBoxResult.Yes) return;

            if (!canDirectDownload)
            {
                try { Process.Start(rel.HtmlUrl); } catch { }
                return;
            }

            DownloadAndApplyUpdate(rel);
        }

        private void DownloadAndApplyUpdate(ReleaseInfo rel)
        {
            if (_downloadingUpdate) return;
            _downloadingUpdate = true;
            _btnCheckUpdate.IsEnabled = false;
            _btnCheckUpdate.Content = "下载中...";
            _btnDeploy.IsEnabled = false;
            AppendLog("更新", "正在下载新版程序：" + rel.TagName + " ...", AppBrushes.Amber);

            string currentExe = Process.GetCurrentProcess().MainModule.FileName;
            string tempNewExe = Path.Combine(Path.GetDirectoryName(currentExe), ".cleansd_update_new.exe");

            ThreadPool.QueueUserWorkItem(_ =>
            {
                string dlErr = null;
                try
                {
                    ServicePointManager.SecurityProtocol = (SecurityProtocolType)3072 | SecurityProtocolType.Tls12;
                    using (var wc = new WebClient())
                    {
                        wc.Proxy = WebRequest.GetSystemWebProxy();
                        wc.Headers.Add("User-Agent", "LUMIX-S5-Luminol-Tools/" + UpdateChecker.APP_VERSION_STR);
                        wc.DownloadFile(rel.ExeDownloadUrl, tempNewExe);
                    }

                    var fi = new FileInfo(tempNewExe);
                    if (!fi.Exists || fi.Length < 65536)
                        throw new Exception("下载文件体积异常（过小）");

                    byte[] mz = new byte[2];
                    using (var fs = File.OpenRead(tempNewExe)) fs.Read(mz, 0, 2);
                    if (mz[0] != 0x4D || mz[1] != 0x5A)
                        throw new Exception("下载文件不是有效的 Windows 可执行程序");
                }
                catch (Exception ex)
                {
                    dlErr = ex.Message;
                    try { if (File.Exists(tempNewExe)) File.Delete(tempNewExe); } catch { }
                }

                _win.Dispatcher.BeginInvoke(new Action(() =>
                {
                    _downloadingUpdate = false;
                    if (dlErr != null)
                    {
                        _btnCheckUpdate.IsEnabled = true;
                        _btnCheckUpdate.Content = "发现新版 " + rel.TagName;
                        UpdateActionButtons();
                        AppendLog("错误", "自动下载失败：" + dlErr, AppBrushes.Red);
                        var fallback = MessageBox.Show(
                            _win,
                            "自动下载新版失败：\n" + dlErr + "\n\n是否改用浏览器打开 GitHub Release 页面手动下载？",
                            "下载失败",
                            MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.Yes);
                        if (fallback == MessageBoxResult.Yes)
                        {
                            try { Process.Start(rel.HtmlUrl); } catch { }
                        }
                        return;
                    }

                    try
                    {
                        string curDir = Path.GetDirectoryName(currentExe);
                        string safeTag = string.IsNullOrWhiteSpace(rel.TagName) ? "latest" : rel.TagName.Trim();
                        if (!safeTag.StartsWith("v", StringComparison.OrdinalIgnoreCase)) safeTag = "v" + safeTag;
                        safeTag = Regex.Replace(safeTag, @"[^A-Za-z0-9.\-]", "");
                        string targetExe = Path.Combine(curDir, "LUMIX_S5_Luminol增强插件工具箱_" + safeTag + ".exe");
                        bool samePath = targetExe.Equals(currentExe, StringComparison.OrdinalIgnoreCase);

                        string batPath = Path.Combine(Path.GetTempPath(), "lumix_s5_tool_update.cmd");
                        string bat;
                        if (samePath)
                        {
                            bat = string.Format(
                                "@echo off\r\n" +
                                "chcp 65001 >nul\r\n" +
                                "setlocal\r\n" +
                                "for /L %%i in (1,1,15) do (\r\n" +
                                "  timeout /t 1 /nobreak >nul\r\n" +
                                "  move /Y \"{0}\" \"{1}\" >nul 2>&1 && goto :launch\r\n" +
                                ")\r\n" +
                                "goto :end\r\n" +
                                ":launch\r\n" +
                                "start \"\" \"{1}\"\r\n" +
                                ":end\r\n" +
                                "del \"%~f0\" >nul 2>&1\r\n",
                                tempNewExe, currentExe);
                        }
                        else
                        {
                            bat = string.Format(
                                "@echo off\r\n" +
                                "chcp 65001 >nul\r\n" +
                                "setlocal\r\n" +
                                "for /L %%i in (1,1,15) do (\r\n" +
                                "  timeout /t 1 /nobreak >nul\r\n" +
                                "  del /F /Q \"{1}\" >nul 2>&1\r\n" +
                                "  move /Y \"{0}\" \"{2}\" >nul 2>&1 && goto :launch\r\n" +
                                ")\r\n" +
                                "goto :end\r\n" +
                                ":launch\r\n" +
                                "del /F /Q \"{1}\" >nul 2>&1\r\n" +
                                "start \"\" \"{2}\"\r\n" +
                                ":end\r\n" +
                                "del \"%~f0\" >nul 2>&1\r\n",
                                tempNewExe, currentExe, targetExe);
                        }
                        File.WriteAllText(batPath, bat, new UTF8Encoding(false));

                        AppendLog("更新", "下载校验通过，正在自动替换并重启新版...", AppBrushes.Green);
                        Process.Start(new ProcessStartInfo
                        {
                            FileName = "cmd.exe",
                            Arguments = "/c \"" + batPath + "\"",
                            WindowStyle = ProcessWindowStyle.Hidden,
                            CreateNoWindow = true,
                            UseShellExecute = false
                        });
                        _win.Close();
                    }
                    catch (Exception ex)
                    {
                        _btnCheckUpdate.IsEnabled = true;
                        UpdateActionButtons();
                        AppendLog("错误", "启动自更新脚本失败：" + ex.Message, AppBrushes.Red);
                    }
                }));
            });
        }

        private void AddToListTxt(string listTxt, string pluginName)
        {
            if (File.Exists(listTxt))
            {
                var lines = File.ReadAllLines(listTxt, Encoding.UTF8).ToList();
                bool exists = lines.Any(l => l.Trim().Equals(pluginName, StringComparison.OrdinalIgnoreCase));
                if (!exists)
                {
                    lines.Add(pluginName);
                    File.WriteAllText(listTxt, string.Join("\r\n", lines) + "\r\n", new UTF8Encoding(false));
                    AppendLog("OK", "已登记到 LIST.TXT：" + pluginName, AppBrushes.Green);
                }
                else
                {
                    AppendLog("跳过", "LIST.TXT 中已存在 " + pluginName, AppBrushes.Amber);
                }
            }
            else
            {
                File.WriteAllText(listTxt, pluginName + "\r\n", new UTF8Encoding(false));
                AppendLog("OK", "已新建 LIST.TXT 并登记 " + pluginName, AppBrushes.Green);
            }
        }

        private void RemoveFromListTxt(string listTxt, string pluginName)
        {
            if (!File.Exists(listTxt)) return;
            var lines = File.ReadAllLines(listTxt, Encoding.UTF8).ToList();
            int removed = lines.RemoveAll(l => l.Trim().Equals(pluginName, StringComparison.OrdinalIgnoreCase));
            if (removed > 0)
            {
                string content = lines.Count > 0 ? (string.Join("\r\n", lines) + "\r\n") : "";
                File.WriteAllText(listTxt, content, new UTF8Encoding(false));
                AppendLog("OK", "已从 LIST.TXT 移除 " + pluginName, AppBrushes.Green);
            }
        }

        private void DeploySelected()
        {
            var entry = GetValidatedDrive();
            if (entry == null) return;

            bool use350Core = (entry.CoreSeries == 2 && _core350Bytes != null) || (_coreBytes == null && _core350Bytes != null);
            byte[] selectedCoreBytes = use350Core ? _core350Bytes : _coreBytes;
            string selectedCoreDesc = use350Core
                ? "S5助手 3.5.0 专用版（含触摸菜单与机内插件管理 · 95.8 KB）"
                : "S5助手 3.0.1~3.2.2 专用版（Luminol 2026-12-13 · 84.9 KB）";

            bool doClean = _chkCleanSd.IsChecked == true && _cleanSdBytes != null;
            bool doKey = _chkMenuKey.IsChecked == true && _menuKeyBytes != null;
            bool doSfx = _chkSfxLib.IsChecked == true && _sfxBytes != null;
            bool doPose = _chkPoseRef.IsChecked == true && _poseBytes != null;
            bool doCore = _chkFocusCore.IsChecked == true && selectedCoreBytes != null;
            bool doLut512 = _chkLut512.IsChecked == true && _lut512Bytes != null;
            if (!doClean && !doKey && !doSfx && !doPose && !doCore && !doLut512) return;

            if (entry.Lut512Ver != null)
            {
                UpdatePluginVersionPill(_pillLut512, _txtPillLut512,
                    entry.Lut512FileExists, entry.Lut512InList, entry.Lut512Ver, entry.Lut512Crc32,
                    _lut512Ver, _lut512Crc32);
            }
            else if (entry.Lut512FileExists)
            {
                if (entry.Lut512Crc32 == 0x3391C700u)
                    SetPill(_pillLut512, _txtPillLut512, "3.5.0 原版(256)", AppBrushes.AmberBg, AppBrushes.AmberBorder, AppBrushes.Amber);
                else if (entry.CoreSeries == 1)
                    SetPill(_pillLut512, _txtPillLut512, "3.2.2 不可用", AppBrushes.RedBg, AppBrushes.RedBorder, AppBrushes.Red);
                else
                    SetPill(_pillLut512, _txtPillLut512, "其他版(慎用)", AppBrushes.RedBg, AppBrushes.RedBorder, AppBrushes.Red);
            }
            else
            {
                SetPill(_pillLut512, _txtPillLut512, "未安装", AppBrushes.NeutralBg, AppBrushes.NeutralBorder, AppBrushes.TextMuted);
            }

            if (entry.IsAbiMismatch)
            {
                var warn = MessageBox.Show(
                    _win,
                    string.Format(
                        "【Luminol 版本不匹配警告】\n\n" +
                        "目标卡：{0}\n" +
                        "检测到核心：{1}\n" +
                        "本工具模块要求：Luminol ABI v{2}\n\n" +
                        "强行写入不匹配版本会导致插件无法加载。确定仍要继续吗？",
                        entry.RootPath, entry.CoreDetail, _pluginAbiMajor),
                    "版本兼容性警告",
                    MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No);
                if (warn != MessageBoxResult.Yes) { AppendLog("取消", "已取消向不兼容版本部署。", AppBrushes.Amber); return; }
            }
            else if (!entry.HasS5Dk && !doCore)
            {
                var warn = MessageBox.Show(
                    _win,
                    string.Format("在 {0} 根目录未发现 S5_DK.BIN。\n请确认已选对安装过 Luminol 的 SD 卡，仍要继续写入吗？", entry.RootPath),
                    "未检测到 Luminol 核心",
                    MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No);
                if (warn != MessageBoxResult.Yes) { AppendLog("取消", "未检测到 S5_DK.BIN，用户取消部署。", AppBrushes.Amber); return; }
            }

            if (doCore)
            {
                if (entry.IsUnknownStockCore)
                {
                    var uwarn = MessageBox.Show(
                        _win,
                        string.Format(
                            "【检测到未知或更新版 S5_DK.BIN 强警告】\n\n" +
                            "当前 SD 卡核心：CRC32 = 0x{0:X8}（{1:F1} KB）\n" +
                            "本工具模块 4 仅针对以下两个已知原版精确适配：\n" +
                            "  • S5助手 3.0.1~3.2.2 原版（CRC32: 0xCCD1D05F）\n" +
                            "  • S5助手 3.5.0 原版（CRC32: 0xAFEE8C70）\n\n" +
                            "你的 SD 卡可能已升级到更高版本的 S5助手或新版 Luminol！\n" +
                            "强行替换 S5_DK.BIN 可能会覆盖掉新版官方功能或修复。\n" +
                            "（建议取消勾选第 4 项，仅安装通用的 1~3 号插件即可）\n\n" +
                            "确定仍要按最接近版本「{2}」强行替换吗？\n（原版将自动备份为 S5_DK.BAK）",
                            entry.CoreCrc32, entry.CoreFileSize / 1024.0, selectedCoreDesc),
                        "未知/更新版核心警告",
                        MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No);
                    if (uwarn != MessageBoxResult.Yes) { AppendLog("取消", "检测到未知/更新版 S5_DK.BIN，用户取消替换。", AppBrushes.Amber); return; }
                }
                else
                {
                    var cwarn = MessageBox.Show(
                        _win,
                        string.Format(
                            "你勾选了「4. 菜单交互优化（S5_DK.BIN）」，将会替换 SD 卡根目录核心文件：\n\n" +
                            "• 当前卡识别版本：{0}\n" +
                            "• 自动匹配刷入版本：{1}\n\n" +
                            "（仅修改 SD 卡核心文件，不刷机身；当前原版将自动备份为 S5_DK.BAK，可随时点「卸载 / 还原勾选项」恢复）\n\n" +
                            "确认执行吗？",
                            string.IsNullOrEmpty(entry.CoreSeriesLabel) ? "未检测到核心" : entry.CoreSeriesLabel,
                            selectedCoreDesc),
                        "确认替换 S5_DK.BIN（双版自动匹配）",
                        MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.Yes);
                    if (cwarn != MessageBoxResult.Yes) { AppendLog("取消", "用户取消替换 S5_DK.BIN。", AppBrushes.Amber); return; }
                }
            }

            if (doLut512)
            {
                bool lutUnknownOrOld = (entry.CoreSeries == 1) ||
                    (entry.Lut512FileExists && entry.Lut512Ver == null && entry.Lut512Crc32 != 0x3391C700u);
                if (lutUnknownOrOld)
                {
                    var lwarn = MessageBox.Show(
                        _win,
                        string.Format(
                            "【LUT 512 扩容版版本不匹配警告】\n\n" +
                            "模块 5（lut17.s5p 512上限版）仅基于 S5助手 3.5.0（原版 CRC32: 0x3391C700）编译！\n" +
                            "• 当前卡核心：{0}\n" +
                            "• 当前卡 lut17.s5p CRC32：0x{1:X8}\n\n" +
                            "强行刷入到 3.2.2 旧卡或更高版本 S5助手卡上可能导致 LUT 异常或覆盖新功能。\n" +
                            "确定仍要继续吗？（原版将自动备份为 MODS\\lut17.bak）",
                            string.IsNullOrEmpty(entry.CoreSeriesLabel) ? "未知" : entry.CoreSeriesLabel,
                            entry.Lut512Crc32),
                        "LUT 512 扩容版兼容性警告",
                        MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No);
                    if (lwarn != MessageBoxResult.Yes) { AppendLog("取消", "检测到 LUT 版本不匹配，用户取消替换 lut17.s5p。", AppBrushes.Amber); return; }
                }
            }

            try
            {
                string modsDir = Path.Combine(entry.RootPath, "MODS");
                string listTxt = Path.Combine(modsDir, "LIST.TXT");
                var doneItems = new List<string>();

                if (doClean || doKey || doSfx || doPose || doLut512) Directory.CreateDirectory(modsDir);

                if (doClean)
                {
                    string dst = Path.Combine(modsDir, "cleansd.s5p");
                    File.WriteAllBytes(dst, _cleanSdBytes);
                    AppendLog("OK", "已写入安全清卡插件：" + dst, AppBrushes.Green);
                    AddToListTxt(listTxt, "cleansd.s5p");
                    doneItems.Add("• 安全清卡插件（cleansd.s5p）");
                }

                if (doKey)
                {
                    string dst = Path.Combine(modsDir, "menukey.s5p");
                    File.WriteAllBytes(dst, _menuKeyBytes);
                    AppendLog("OK", "已写入快捷键唤起插件：" + dst, AppBrushes.Green);
                    AddToListTxt(listTxt, "menukey.s5p");
                    doneItems.Add("• Luminol 菜单快捷键插件（menukey.s5p）");
                }

                if (doSfx)
                {
                    string dst = Path.Combine(modsDir, "sfx.s5p");
                    string bak = Path.Combine(modsDir, "sfx.bak");
                    if (File.Exists(dst) && !File.Exists(bak) && entry.SfxVer == null)
                    {
                        File.Copy(dst, bak, false);
                        AppendLog("备份", "已备份原版 sfx.s5p 到：" + bak, AppBrushes.Amber);
                    }
                    File.WriteAllBytes(dst, _sfxBytes);
                    AppendLog("OK", "已写入增强版音频库提示音插件：" + dst, AppBrushes.Green);
                    AddToListTxt(listTxt, "sfx.s5p");
                    Directory.CreateDirectory(Path.Combine(entry.RootPath, "SFX"));
                    doneItems.Add(string.Format("• 自定义音效插件（sfx.s5p v{0}）", _sfxVer != null ? _sfxVer.ToString(3) : "2.3.0"));
                }

                if (doPose)
                {
                    string dst = Path.Combine(modsDir, "pose.s5p");
                    File.WriteAllBytes(dst, _poseBytes);
                    AppendLog("OK", "已写入动作与参考图插件（触控版）：" + dst, AppBrushes.Green);
                    AddToListTxt(listTxt, "pose.s5p");
                    Directory.CreateDirectory(Path.Combine(entry.RootPath, "POSES"));
                    Directory.CreateDirectory(Path.Combine(entry.RootPath, "REFS"));
                    doneItems.Add(string.Format("• 取景动作线稿与参考图插件（pose.s5p v{0}）", _poseVer != null ? _poseVer.ToString(3) : "1.0.0"));
                }

                if (doCore)
                {
                    string s5dk = Path.Combine(entry.RootPath, "S5_DK.BIN");
                    string s5bak = Path.Combine(entry.RootPath, "S5_DK.BAK");
                    if (File.Exists(s5dk) && !entry.HasL1FocusCore)
                    {
                        File.Copy(s5dk, s5bak, true);
                        AppendLog("备份", "已备份当前原版核心到：" + s5bak, AppBrushes.Amber);
                    }
                    File.WriteAllBytes(s5dk, selectedCoreBytes);
                    AppendLog("OK", "已写入 " + selectedCoreDesc + "：" + s5dk, AppBrushes.Green);
                    doneItems.Add("• 菜单交互优化核心：" + selectedCoreDesc);
                }

                if (doLut512)
                {
                    string dst = Path.Combine(modsDir, "lut17.s5p");
                    string bak = Path.Combine(modsDir, "lut17.bak");
                    if (File.Exists(dst) && entry.Lut512Ver == null)
                    {
                        File.Copy(dst, bak, true);
                        AppendLog("备份", "已备份原版 lut17.s5p 到：" + bak, AppBrushes.Amber);
                    }
                    File.WriteAllBytes(dst, _lut512Bytes);
                    AppendLog("OK", "已写入 512 上限扩容版 LUT 插件：" + dst, AppBrushes.Green);
                    AddToListTxt(listTxt, "lut17.s5p");
                    doneItems.Add(string.Format("• LUT 512 扩容版插件（lut17.s5p v{0}，适配 S5助手 3.5.0）",
                        _lut512Ver != null ? _lut512Ver.ToString(3) : "1.0.0"));
                }

                RefreshDrives(false);
                AppendLog("完成", "所选模块部署完成！请在 Windows 安全弹出 " + entry.RootPath + " 后插回相机。", AppBrushes.Green);

                string tip = "部署成功！已完成：\n" + string.Join("\n", doneItems) + "\n\n后续步骤：\n" +
                    "1. 在 Windows 右下角「安全弹出」" + entry.RootPath + " 后插回相机；\n";
                int stepNo = 2;
                if (doPose && !entry.HasPosePack && !entry.HasRefPack)
                {
                    tip += string.Format("{0}. 尚未检测到动作/参考图库，请点界面上方「写入动作库」或「打包参考照片」导入图库；\n", stepNo++);
                }
                else if (doPose)
                {
                    tip += string.Format("{0}. 取景时按 DISP+Q 打开快捷面板（或在 Luminol →「动作参考」开启，支持背屏触控点选）；\n", stepNo++);
                }
                if (doKey) tip += string.Format("{0}. 进 Luminol →「全局设置 → 按键映射」为「唤起 Luminol 菜单」绑定实体键；\n", stepNo++);
                if (doClean) tip += string.Format("{0}. 安全清卡前请先备份重要照片，清完建议按提示重启相机。", stepNo++);

                MessageBox.Show(_win, tip, "部署成功", MessageBoxButton.OK, MessageBoxImage.Information);
            }
            catch (Exception ex)
            {
                AppendLog("错误", "部署失败：" + ex.Message, AppBrushes.Red);
                MessageBox.Show(_win, "部署失败：\n" + ex.Message, "错误", MessageBoxButton.OK, MessageBoxImage.Error);
            }
        }

        private void UninstallSelected()
        {
            var entry = GetValidatedDrive();
            if (entry == null) return;

            bool doClean = _chkCleanSd.IsChecked == true;
            bool doKey = _chkMenuKey.IsChecked == true;
            bool doSfx = _chkSfxLib.IsChecked == true;
            bool doPose = _chkPoseRef.IsChecked == true;
            bool doCore = _chkFocusCore.IsChecked == true;
            bool doLut512 = _chkLut512.IsChecked == true;
            if (!doClean && !doKey && !doSfx && !doPose && !doCore && !doLut512) return;

            var actions = new List<string>();
            if (doClean) actions.Add("• 卸载安全清卡插件（cleansd.s5p）");
            if (doKey) actions.Add("• 卸载菜单快捷键插件（menukey.s5p）");
            if (doSfx) actions.Add(entry.SfxBakExists ? "• 从 sfx.bak 还原原版 sfx.s5p" : "• 卸载增强版提示音插件（sfx.s5p）");
            if (doPose) actions.Add("• 卸载动作与参考图插件（pose.s5p，保留 POSES/REFS 图库文件）");
            if (doCore) actions.Add("• 从 S5_DK.BAK 还原原版 S5_DK.BIN");
            if (doLut512) actions.Add("• 从 MODS\\lut17.bak 还原原版 lut17.s5p（256 上限）");

            var confirm = MessageBox.Show(
                _win,
                "确定对 " + entry.RootPath + " 执行以下操作吗？\n\n" + string.Join("\n", actions) + "\n\n不会影响其他插件、LUT 或照片。",
                "确认卸载 / 还原",
                MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.No);
            if (confirm != MessageBoxResult.Yes) return;

            try
            {
                string modsDir = Path.Combine(entry.RootPath, "MODS");
                string listTxt = Path.Combine(modsDir, "LIST.TXT");

                if (doClean)
                {
                    string p = Path.Combine(modsDir, "cleansd.s5p");
                    if (File.Exists(p)) { File.Delete(p); AppendLog("OK", "已删除 " + p, AppBrushes.Green); }
                    RemoveFromListTxt(listTxt, "cleansd.s5p");
                }

                if (doKey)
                {
                    string p = Path.Combine(modsDir, "menukey.s5p");
                    if (File.Exists(p)) { File.Delete(p); AppendLog("OK", "已删除 " + p, AppBrushes.Green); }
                    RemoveFromListTxt(listTxt, "menukey.s5p");
                }

                if (doSfx)
                {
                    string p = Path.Combine(modsDir, "sfx.s5p");
                    string bak = Path.Combine(modsDir, "sfx.bak");
                    if (File.Exists(bak))
                    {
                        File.Copy(bak, p, true);
                        AppendLog("OK", "已从 sfx.bak 还原原版 sfx.s5p", AppBrushes.Green);
                    }
                    else
                    {
                        if (File.Exists(p)) { File.Delete(p); AppendLog("OK", "已删除 " + p, AppBrushes.Green); }
                        RemoveFromListTxt(listTxt, "sfx.s5p");
                    }
                }

                if (doPose)
                {
                    string p = Path.Combine(modsDir, "pose.s5p");
                    if (File.Exists(p)) { File.Delete(p); AppendLog("OK", "已删除 " + p, AppBrushes.Green); }
                    RemoveFromListTxt(listTxt, "pose.s5p");
                }

                if (doCore)
                {
                    string s5dk = Path.Combine(entry.RootPath, "S5_DK.BIN");
                    string s5bak = Path.Combine(entry.RootPath, "S5_DK.BAK");
                    if (File.Exists(s5bak))
                    {
                        File.Copy(s5bak, s5dk, true);
                        AppendLog("OK", "已从 S5_DK.BAK 还原原版 S5_DK.BIN", AppBrushes.Green);
                    }
                    else
                    {
                        AppendLog("跳过", "未找到 S5_DK.BAK 备份文件，无法自动还原核心。", AppBrushes.Amber);
                    }
                }

                if (doLut512)
                {
                    string p = Path.Combine(modsDir, "lut17.s5p");
                    string bak = Path.Combine(modsDir, "lut17.bak");
                    if (File.Exists(bak))
                    {
                        File.Copy(bak, p, true);
                        AppendLog("OK", "已从 lut17.bak 还原原版 lut17.s5p", AppBrushes.Green);
                    }
                    else
                    {
                        AppendLog("跳过", "未找到 MODS\\lut17.bak 备份文件，为避免丢失 LUT 功能已跳过删除。", AppBrushes.Amber);
                    }
                }

                RefreshDrives(false);
                MessageBox.Show(_win, "已按勾选完成卸载 / 还原操作。", "操作完成", MessageBoxButton.OK, MessageBoxImage.Information);
            }
            catch (Exception ex)
            {
                AppendLog("错误", "卸载 / 还原失败：" + ex.Message, AppBrushes.Red);
                MessageBox.Show(_win, "操作失败：\n" + ex.Message, "错误", MessageBoxButton.OK, MessageBoxImage.Error);
            }
        }

        [STAThread]
        private static void Main(string[] args)
        {
            new DeployApp().Run(args);
        }
    }
}
