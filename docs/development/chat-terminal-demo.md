# Chat and Terminal Demo Recording

This is the repeatable recording path for the VirtualBox developer preview. It
uses the normal desktop `INIT.ELF`, the real `/AI_SVC.ELF`, and the resident
model disk. The GUI launch mode is only a display choice; it does not bypass
the AST, capability, approval, or verification paths.

## Prepare and launch

From WSL or Linux, provision the approval key in the environment used for the
release image:

```sh
export SUTRA_APPROVAL_KEY_HEX=...       # deployment input; do not commit it
export SUTRA_MODEL_RAM_MB=4096
export SUTRA_MODEL_CPUS=4
export SUTRA_MODEL_DISPLAY=gui
scripts/run_model.sh vbox-bios
```

The VM opens in a normal VirtualBox window. Use a 1280x720 host recording area
if possible. The first model request includes resident loading and can take
several minutes on a CPU-only developer machine; the Chat and Terminal headers
show elapsed `working Ns` status instead of appearing frozen.

Repeat the same demo with `SUTRA_MODEL_RAM_MB=6144` for the RAM comparison. Keep
`SUTRA_MODEL_CPUS=4` in both runs so the comparison reflects the intended
VirtualBox profile.

## Suggested scenes

1. After boot, the preview opens **Chat** and **sutra-shell** together. The title
   bars show the real guest-service state, and Chat's card identifies the shared
   IPC path.
2. Send in Chat: `What is two plus two? Answer with the word four.`
3. Leave the elapsed `working Ns` status visible until the real reply arrives.
4. Click the Terminal taskbar button or its window and send: `Say the word four.
   Reply with one word.`
5. For the agentic action scene, send a bounded request such as
    `Create the folder /HOME/DEMO`. Approve the exact proposal in the desktop
    modal, then show the `[verified]` result and the folder in **Files**.
6. For the multi-step coding scene, send one request such as: `Create
   /HOME/HELLO and write a Hello World program in C, Python, JavaScript, Go,
   and Rust as separate files.` Approve each named `fs.mkdir`/`fs.write`
   proposal; the service continues only from real verified results and reports
   a final summary after all requested files are complete.
7. Scroll Chat while a reply is present to show that long streamed replies do
   not hide the newest content.

Keep the prompts short. A single model turn is still measured in minutes for
prefill and seconds per generated token on the current CPU profile, so a short
answer makes the capability path clear without producing a very long wait.

## Evidence and shutdown

Keep the VM serial log alongside the recording:

```sh
tail -f build/sutra-os-model-bios-serial.log
```

The log should show the resident model marker and the service timing markers
(`prefill_ms`, `logits_ms`, and `decode_ms`). After recording, stop the VM with
controlled power-off and retain the serial log with the video notes. Do not
present a GUI frame as proof by itself; the serial markers and verified tool
result are the evidence that the Chat and Terminal paths used the real guest
service.

On Windows, OBS Studio or Xbox Game Bar can capture the VirtualBox window. The
repository does not require a recorder, so the same runbook works on a clean
machine with either recorder.
