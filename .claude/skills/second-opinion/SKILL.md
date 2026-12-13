---
name: second-opinion
description: Ask agy (Gemini 4 Neon at xhigh) about a problem someone is stuck on, once the owner has said yes. agy runs in tmux.
---

# agy

* agy is signed in only in the owner's accounts on the Mac. It runs only on the owner's yes, as `AGENTS.md` says: one job at a time, a narrow prompt, and a read-only job. Treat it as unavailable only when it says so.
* agy, Google's Antigravity CLI, runs as an interactive session in a tmux session of its own, since its headless `agy -p` is flaky: `tmux new-session -d -s agy -x 200 -y 50 -c CHECKOUT 'agy --mode plan --model gemini-4-neon-xhigh --dangerously-skip-permissions'`; plan mode reads and does not edit, and `--dangerously-skip-permissions` is the owner's standing order, since without it agy stops for an approval before every shell command. Write the prompt to a file under `build/flow/coordinator/second-opinion/`, send `Escape` to clear any banner, then `tmux send-keys -t agy -l 'Read FILE and answer it.'` and `tmux send-keys -t agy Enter`. Once its input line returns, keep the answer with `tmux capture-pane -t agy -p -J -S - > ANSWER` and kill the session. Run it on Gemini 4 Neon at xhigh, with `--model gemini-4-neon-xhigh`, since its settings file defaults to Neon at high; `agy models` lists the others. The prompt tells it to read `AGENTS.md`.
* The prompt gives the milestone, the files, the question and what would settle it, and says to use no subagents. Check every claim in the answer against the code before using it.
* Run a long job in the background with the tool's own notice when it ends, and read its answer before reporting it.
