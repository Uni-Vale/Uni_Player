from uni_audio.api import UniAudioClient
with UniAudioClient() as p:
    p.open_paths([r"C:\Users\Uni\Music\Mareux - The Perfect Girl (The Motion Retrowave Remix).mp3"]); p.play(); p.set_volume(0.5)
    print(p.state()["status"])
    p.command("set_app", fx_tail=True)   # любая команда протокола