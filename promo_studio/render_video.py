import os, sys, time, threading, subprocess, http.server, socketserver
import imageio_ffmpeg
from playwright.sync_api import sync_playwright

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(BASE_DIR)
CHROME_PATH = r"C:\Program Files\Google\Chrome\Application\chrome.exe"
AUDIO_WAV = os.path.join(BASE_DIR, "soundtrack_45s.wav")
OUTPUT_MP4 = os.path.join(PROJECT_DIR, "Smart_Maintenance_Reminder_Commercial_45s.mp4")

FPS = 30
DURATION = 45.0
TOTAL_FRAMES = int(FPS * DURATION) # 1350 frames

class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=BASE_DIR, **kwargs)
    def log_message(self, format, *args):
        pass

def start_server():
    httpd = socketserver.TCPServer(("127.0.0.1", 0), QuietHandler)
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd, port

def render_keyframes():
    httpd, port = start_server()
    url = f"http://127.0.0.1:{port}/samsung_commercial_45s.html?render=1"
    test_times = [2.2, 13.5, 26.2, 35.8, 42.8]
    with sync_playwright() as p:
        browser = p.chromium.launch(
            executable_path=CHROME_PATH,
            headless=True,
            args=["--enable-webgl", "--ignore-gpu-blocklist", "--use-gl=angle", "--use-angle=swiftshader"]
        )
        page = browser.new_page(viewport={"width": 1920, "height": 1080})
        page.goto(url, wait_until="networkidle")
        page.wait_for_function("() => typeof window.renderAtTime === 'function'")
        for t in test_times:
            page.evaluate(f"window.renderAtTime({t})")
            out = os.path.join(BASE_DIR, f"preview_{t:.1f}s.png")
            page.screenshot(path=out, type="png")
            print("Saved keyframe:", out)
        browser.close()
    httpd.shutdown()

def render_full_video():
    httpd, port = start_server()
    url = f"http://127.0.0.1:{port}/samsung_commercial_45s.html?render=1"
    ffmpeg_exe = imageio_ffmpeg.get_ffmpeg_exe()
    ffmpeg_log = os.path.join(BASE_DIR, "ffmpeg_encode.log")

    # Pipe raw high-quality JPEG frames directly into ffmpeg H.264 + AAC 45s soundtrack
    cmd = [
        ffmpeg_exe, "-y",
        "-f", "image2pipe",
        "-vcodec", "mjpeg",
        "-r", str(FPS),
        "-i", "-",
        "-i", AUDIO_WAV,
        "-c:v", "libx264",
        "-preset", "medium",
        "-crf", "16",
        "-pix_fmt", "yuv420p",
        "-c:a", "aac",
        "-b:a", "192k",
        "-shortest",
        "-movflags", "+faststart",
        OUTPUT_MP4
    ]

    log_f = open(ffmpeg_log, "wb")
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=log_f)
    t0 = time.time()

    with sync_playwright() as p:
        # Try hardware D3D11 WebGL first for 5-10x faster rendering
        browser = p.chromium.launch(
            executable_path=CHROME_PATH,
            headless=True,
            args=["--enable-webgl", "--ignore-gpu-blocklist", "--use-gl=angle", "--use-angle=d3d11"]
        )
        page = browser.new_page(viewport={"width": 1920, "height": 1080})
        page.goto(url, wait_until="networkidle")
        page.wait_for_function("() => typeof window.renderAtTime === 'function'")

        for i in range(TOTAL_FRAMES):
            t_sec = i / FPS
            page.evaluate(f"window.renderAtTime({t_sec:.4f})")
            jpg_bytes = page.screenshot(type="jpeg", quality=95)
            proc.stdin.write(jpg_bytes)
            if i % 90 == 0:
                elapsed = time.time() - t0
                print(f"Progress: {i}/{TOTAL_FRAMES} frames ({i*100/TOTAL_FRAMES:.1f}%) - {elapsed:.1f}s", flush=True)

        browser.close()

    proc.stdin.close()
    ret = proc.wait()
    log_f.close()
    httpd.shutdown()

    if ret != 0:
        with open(ffmpeg_log, "r", errors="ignore") as lf:
            print("FFMPEG ERROR:", lf.read()[-1200:])
        sys.exit(ret)
    print(f"DONE! Video written to {OUTPUT_MP4} in {time.time() - t0:.1f}s", flush=True)

if __name__ == "__main__":
    if "--test" in sys.argv:
        render_keyframes()
    else:
        render_full_video()
