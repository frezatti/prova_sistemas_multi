## Pipeline


# Transmissor com ./transmissor_tee --gravar aula.mkv; -e = Ctrl+C manda EOS e fecha o arquivo

# Receptor com ./receptor_tee --gravar recebido.mkv

# Conferir / reproduzir o arquivo

```bash
gst-discoverer-1.0 aula.mkv
gst-launch-1.0 filesrc location=aula.mp4 ! qtdemux ! h264parse ! avdec_h264 ! videoconvert ! autovideosink
```

## Como compilar

```bash
make                  
gcc -Wall -Wextra transmissor_tee.c -o transmissor_tee $(pkg-config --cflags --libs gstreamer-1.0)
gcc -Wall -Wextra receptor_tee.c    -o receptor_tee    $(pkg-config --cflags --libs gstreamer-1.0)
```
Requer GStreamer ≥ 1.20 (`gst_element_request_pad_simple`; em versões antigas troque por `gst_element_get_request_pad`).

## Como executar

Mesma máquina:
```bash
./receptor_tee    --endereco 127.0.0.1 --porta 5000 --gravar recebido.mkv
./transmissor_tee --host 127.0.0.1 --porta 5000 --gravar aula.mkv
# durante a execução digite e tecle Enter:  g = grava em arquivo novo (gravacao_AAAAMMDD_HHMMSS.mkv), s = para, q = sai
./transmissor_tee --sem-rede --formato mp4          # só prévia + gravações por tecla em MP4
```
Duas máquinas (receptor em 192.168.0.20): `./receptor_tee --porta 5000 --gravar recebido.mkv` e `./transmissor_tee --host 192.168.0.20 --porta 5000 --fonte webcam`.

Opções do transmissor: `--host --porta --fonte teste|webcam --largura --altura --fps --bitrate --bitrate-gravacao --gravar ARQ --formato mkv|mp4|ts --prefixo --sem-janela --sem-rede --duracao`.
Opções do receptor: `--endereco --porta --latencia --gravar ARQ --formato --prefixo --sem-janela --duracao`.
Ctrl+C, `q` e `--duracao` mandam EOS: o arquivo é finalizado (MP4 sem EOS fica ilegível; MKV/TS ainda abrem).


