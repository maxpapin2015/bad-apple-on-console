/*
  ASCII Video Player - Native FPS with ▄ half-blocks
  Automatically matches video FPS
*/

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <conio.h>
#include <opencv2/opencv.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include <cmath>
#include <array>

#pragma comment(lib, "winmm.lib")

namespace fs = std::filesystem;
using clk = std::chrono::steady_clock;
using fms = std::chrono::duration<double, std::milli>;

static std::atomic<bool> g_quit{false};
static std::atomic<int> g_console_cols{80};
static std::atomic<int> g_console_rows{24};

// ─────────────────────────────────────────────────────────────────
// LUT для ▄ полублоков
// ─────────────────────────────────────────────────────────────────
static const int CELL_LEN = 48;
alignas(64) static char g_lut[256][256][CELL_LEN];

static void build_lut()
{
    for (int bottom = 0; bottom < 256; ++bottom) {
        for (int top = 0; top < 256; ++top) {
            snprintf(g_lut[bottom][top], CELL_LEN,
                "\033[38;2;%d;%d;%dm\033[48;2;%d;%d;%dm\xE2\x96\x84",
                bottom, bottom, bottom,
                top, top, top);
        }
    }
}

static const char ROW_RESET[] = "\033[0m\n";
static const int ROW_RESET_LEN = 5;

// ─────────────────────────────────────────────────────────────────
// CONSOLE
// ─────────────────────────────────────────────────────────────────
static HANDLE g_hConsole = nullptr;

static void setup_console()
{
    g_hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
    
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    
    DWORD mode = 0;
    GetConsoleMode(g_hConsole, &mode);
    mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT;
    SetConsoleMode(g_hConsole, mode);
    
    CONSOLE_CURSOR_INFO ci;
    GetConsoleCursorInfo(g_hConsole, &ci);
    ci.bVisible = FALSE;
    SetConsoleCursorInfo(g_hConsole, &ci);
    
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    GetConsoleScreenBufferInfo(g_hConsole, &csbi);
    
    int cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    int rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    
    g_console_cols.store(cols);
    g_console_rows.store(rows);
}

static void restore_console()
{
    CONSOLE_CURSOR_INFO ci{20, TRUE};
    SetConsoleCursorInfo(g_hConsole, &ci);
    std::cout << "\033[0m";
}

static void get_console_size()
{
    CONSOLE_SCREEN_BUFFER_INFO csbi{};
    if (!GetConsoleScreenBufferInfo(g_hConsole, &csbi)) return;
    
    int cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    int rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    
    if (cols < 20) cols = 80;
    if (rows < 10) rows = 24;
    
    g_console_cols.store(cols);
    g_console_rows.store(rows);
}

// ─────────────────────────────────────────────────────────────────
// RENDER
// ─────────────────────────────────────────────────────────────────
static void render_from_gray(const cv::Mat &gray, int cols, std::vector<char> &out)
{
    if (gray.empty()) return;
    
    int rows_px = gray.rows;
    int text_rows = rows_px / 2;
    
    size_t needed = (size_t)text_rows * (cols * CELL_LEN + ROW_RESET_LEN) + 256;
    out.clear();
    out.reserve(needed);

    for (int r = 0; r < rows_px - 1; r += 2) {
        const uint8_t *top_row = gray.ptr<uint8_t>(r);
        const uint8_t *bot_row = gray.ptr<uint8_t>(r + 1);

        for (int c = 0; c < cols; ++c) {
            const char *cell = g_lut[bot_row[c]][top_row[c]];
            out.insert(out.end(), cell, cell + CELL_LEN);
        }
        out.insert(out.end(), ROW_RESET, ROW_RESET + ROW_RESET_LEN);
    }
}

// ─────────────────────────────────────────────────────────────────
// AUDIO
// ─────────────────────────────────────────────────────────────────
static const int SAMPLE_RATE = 44100;
static const int AUDIO_CH = 2;
static const int BUF_SAMPLES = 8192;
static const int BUF_COUNT = 8;

static HWAVEOUT g_hWave = nullptr;
static WAVEHDR g_whdr[BUF_COUNT] = {};
static std::vector<short> g_wbuf[BUF_COUNT];
static HANDLE g_buf_event = nullptr;

static void CALLBACK wave_cb(HWAVEOUT, UINT msg, DWORD_PTR, DWORD_PTR, DWORD_PTR)
{
    if (msg == WOM_DONE) SetEvent(g_buf_event);
}

static bool open_waveout()
{
    g_buf_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = AUDIO_CH;
    wfx.nSamplesPerSec = SAMPLE_RATE;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = AUDIO_CH * 2;
    wfx.nAvgBytesPerSec = SAMPLE_RATE * AUDIO_CH * 2;
    
    return waveOutOpen(&g_hWave, WAVE_MAPPER, &wfx,
                       (DWORD_PTR)wave_cb, 0, CALLBACK_FUNCTION) == MMSYSERR_NOERROR;
}

static void close_waveout()
{
    if (!g_hWave) return;
    waveOutReset(g_hWave);
    for (int i = 0; i < BUF_COUNT; ++i)
        if (g_whdr[i].dwFlags & WHDR_PREPARED)
            waveOutUnprepareHeader(g_hWave, &g_whdr[i], sizeof(WAVEHDR));
    waveOutClose(g_hWave);
    g_hWave = nullptr;
    if (g_buf_event) { CloseHandle(g_buf_event); g_buf_event = nullptr; }
}

static void write_pcm(const short* data, int n_shorts)
{
    int slot = -1;
    while (!g_quit.load()) {
        for (int i = 0; i < BUF_COUNT; ++i) {
            if (!(g_whdr[i].dwFlags & WHDR_INQUEUE)) {
                if (g_whdr[i].dwFlags & WHDR_PREPARED)
                    waveOutUnprepareHeader(g_hWave, &g_whdr[i], sizeof(WAVEHDR));
                slot = i; break;
            }
        }
        if (slot >= 0) break;
        WaitForSingleObject(g_buf_event, 10);
    }
    if (slot < 0 || g_quit.load()) return;

    g_wbuf[slot].assign(data, data + n_shorts);
    ZeroMemory(&g_whdr[slot], sizeof(WAVEHDR));
    g_whdr[slot].lpData = (LPSTR)g_wbuf[slot].data();
    g_whdr[slot].dwBufferLength = n_shorts * sizeof(short);
    waveOutPrepareHeader(g_hWave, &g_whdr[slot], sizeof(WAVEHDR));
    waveOutWrite(g_hWave, &g_whdr[slot], sizeof(WAVEHDR));
}

static std::string g_video_path;

static void audio_thread_func()
{
    if (!open_waveout()) return;

    std::string cmd = "ffmpeg -hide_banner -loglevel quiet -i \""
                    + g_video_path
                    + "\" -f s16le -acodec pcm_s16le -ar 44100 -ac 2 -";

    HANDLE pipe_read = nullptr, pipe_write = nullptr;
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    CreatePipe(&pipe_read, &pipe_write, &sa, 0);
    SetHandleInformation(pipe_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.hStdOutput = pipe_write;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    std::vector<char> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(0);

    if (!CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr,
                        TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pipe_read); CloseHandle(pipe_write);
        close_waveout(); return;
    }
    CloseHandle(pipe_write);

    const int READ_SHORTS = BUF_SAMPLES * AUDIO_CH;
    std::vector<short> pcm(READ_SHORTS);
    DWORD bytes_read = 0;

    while (!g_quit.load()) {
        BOOL ok = ReadFile(pipe_read, pcm.data(),
                           READ_SHORTS * sizeof(short), &bytes_read, nullptr);
        if (!ok || bytes_read == 0) break;
        write_pcm(pcm.data(), bytes_read / sizeof(short));
    }

    TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    CloseHandle(pipe_read);
    Sleep(300);
    close_waveout();
}

// ─────────────────────────────────────────────────────────────────
// KEYBOARD
// ─────────────────────────────────────────────────────────────────
static void keyboard_thread()
{
    while (!g_quit.load()) {
        if (_kbhit()) {
            int ch = _getch();
            if (ch == 'q' || ch == 'Q' || ch == 27) g_quit.store(true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// ─────────────────────────────────────────────────────────────────
// UTILITIES
// ─────────────────────────────────────────────────────────────────
static bool ffmpeg_available()
{
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    char cmd[] = "ffmpeg -version";
    if (!CreateProcessA(nullptr, cmd, nullptr, nullptr,
                        FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 3000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return code == 0;
}

static std::string find_first(const fs::path &dir, const std::string &ext)
{
    try {
        for (auto &e : fs::directory_iterator(dir)) {
            if (!e.is_regular_file()) continue;
            if (_stricmp(e.path().extension().string().c_str(), ext.c_str()) == 0)
                return e.path().string();
        }
    } catch (...) {}
    return {};
}

// ─────────────────────────────────────────────────────────────────
// MAIN VIDEO LOOP - Native FPS
// ─────────────────────────────────────────────────────────────────
static void play_video(const std::string &video_path, bool has_ffmpeg)
{
    cv::VideoCapture cap(video_path);
    if (!cap.isOpened()) { 
        std::cerr << "Cannot open: " << video_path << "\n"; 
        return; 
    }

    double fps = cap.get(cv::CAP_PROP_FPS);
    if (fps <= 0 || fps > 120) fps = 30.0;

    if (has_ffmpeg) {
        g_video_path = video_path;
        std::thread(audio_thread_func).detach();
    }

    get_console_size();
    int cols = g_console_cols.load();
    int rows = g_console_rows.load();
    int rows_px = (rows - 1) * 2;
    if (rows_px < 2) rows_px = 2;
    if (rows_px & 1) rows_px--;
    
    std::vector<char> render_buf;
    render_buf.reserve((rows - 1) * cols * CELL_LEN + 512);

    cv::Mat frame, gray, small;
    int frame_idx = 0;
    char status_buf[128];

    auto video_start = clk::now();

    while (!g_quit.load()) {
        if (!cap.read(frame) || frame.empty()) {
            cap.set(cv::CAP_PROP_POS_FRAMES, 0);
            frame_idx = 0;
            video_start = clk::now();
            continue;
        }

        if (frame_idx % 30 == 0) {
            get_console_size();
            cols = g_console_cols.load();
            rows = g_console_rows.load();
            rows_px = (rows - 1) * 2;
            if (rows_px < 2) rows_px = 2;
            if (rows_px & 1) rows_px--;
            render_buf.reserve((rows - 1) * cols * CELL_LEN + 512);
        }

        cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
        cv::resize(gray, small, cv::Size(cols, rows_px), 0, 0, cv::INTER_NEAREST);

        render_from_gray(small, cols, render_buf);

        int slen = snprintf(status_buf, sizeof(status_buf),
            "\033[0m  Frame:%d  FPS:%.0f  %s  Q=quit  ",
            frame_idx, fps,
            has_ffmpeg ? "[audio]" : "[no audio]");
        render_buf.insert(render_buf.end(), status_buf, status_buf + slen);

        COORD pos = {0, 0};
        SetConsoleCursorPosition(g_hConsole, pos);
        DWORD written;
        WriteConsoleA(g_hConsole, render_buf.data(), (DWORD)render_buf.size(), &written, nullptr);

        frame_idx++;

        // Синхронизация с родным FPS видео
        double expected_time = (frame_idx / fps) * 1000.0;
        double actual_time = fms(clk::now() - video_start).count();
        double sleep_t = expected_time - actual_time;
        
        if (sleep_t > 0.5) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds((int)sleep_t));
        }
    }
    
    cap.release();
}

// ─────────────────────────────────────────────────────────────────
// MAIN
// ─────────────────────────────────────────────────────────────────
int main(int argc, char *argv[])
{
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    setup_console();
    build_lut();

    char exe_path[MAX_PATH]{};
    GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
    fs::path exe_dir = fs::path(exe_path).parent_path();

    std::string video_path;
    if (argc >= 2) video_path = argv[1];
    else video_path = find_first(exe_dir, ".mp4");

    if (video_path.empty()) {
        std::cerr << "No .mp4 found. Usage: player.exe [video.mp4]\n";
        system("pause"); return 1;
    }

    bool has_ffmpeg = ffmpeg_available();

    // Получаем FPS видео для отображения
    cv::VideoCapture temp_cap(video_path);
    double video_fps = temp_cap.get(cv::CAP_PROP_FPS);
    if (video_fps <= 0) video_fps = 30.0;
    temp_cap.release();

    std::cout << "\n  ASCII Video Player - Native FPS\n"
              << "  Video: " << fs::path(video_path).filename() << "\n"
              << "  FPS:   " << video_fps << " (native)\n"
              << "  Audio: " << (has_ffmpeg ? "ffmpeg" : "not available") << "\n"
              << "  Chars: ▄ half-blocks\n"
              << "\n  Starting in 2 seconds... (Q/ESC to quit)\n";
    Sleep(2000);
    system("cls");

    std::thread kb(keyboard_thread);
    play_video(video_path, has_ffmpeg);
    g_quit.store(true);
    kb.join();

    system("cls");
    restore_console();
    std::cout << "Done.\n";
    return 0;
}
