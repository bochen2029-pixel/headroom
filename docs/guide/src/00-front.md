# About this guide {#about .unnumbered}

```{=latex}
\markboth{About this guide}{}
```

This guide describes Headroom 0.2.0, a foreground-first resource governor for Windows 11. It keeps
the desktop responsive while heavy background work runs, by putting that work in a *bucket* that
runs at lower priority on fewer cores, and it never limits your side of the machine. The guide is
one book in three parts.

- **Part I, User Guide**, for anyone who runs Headroom on their own desktop: what it does and does
  not do, how to build and start it, the knob, the tray, memory and disk protection, the emergency
  blow, and how to undo everything.
- **Part II, Administrator Guide**, for whoever sets it up and answers for it: its files and names,
  starting at logon, every configuration key, act mode and the classifier, the safety model,
  security, logs and diagnostics, and uninstalling.
- **Part III, Developer Guide**, for whoever changes it: the design in brief, the source layout,
  building, testing, the house rules and the roadmap.

The appendices hold the command reference, the default configuration exactly as the program prints
it, a glossary, every measured result with its conditions, and the license.

**Conventions.** Commands are shown as typed in a terminal; `headroom` stands for `headroom.exe` in
the folder you unzipped or built it in, or on your `PATH`. Settings are written `[table] key`, as in
`[blow] keep`. A reference such as D61 names a decision record in `docs/DECISIONS.md`; F42 names a
finding, and T5 an experiment, in the claims ledger, `docs/CLAIMS.md`; spec §9 names a section of
the design, `headroom-spec-draft.md`. All of them are in the repository, with
`docs/ROADMAP.md`, which holds each stage's acceptance list, and each gives the evidence behind
what this guide states in a sentence.

**Numbers.** Every measurement in this guide was made on one 8-core, 16-thread desktop running
Windows 11, with User Account Control turned off. Appendix \ref{app-measured} gives each one with
its conditions. None is a promise about another machine. The other numbers are settings and their
defaults, which the program itself prints (Appendix \ref{app-config}).

::: {.status title="Status of version 0.2.0, December 3, 2026"}
- **Built, with every item of its acceptance list met: stage 1, the CPU core.** The bucket, the
  fence and the knob; `headroom run`; act mode; the journal and the guard; the tray, the flyout
  and the hotkeys; starting at logon.
- **Built, with every item of its acceptance list met: stage 2, memory and disk space.** The memory
  ladder (gate, squeeze, pause, resume) and the disk-space watch. The memory item (an eater in the
  bucket may not hold available memory below half the margin for more than 5 s) is met **at its
  limit**: 5.0\ s in the worst of three runs, and a slower machine could go over (F44). An eater at
  about 2 GiB/s was paused before memory ran out (F45).
- **Built: the emergency blow**, fired only by a person who presses and holds BLOW NOW on the tray
  panel for one second and lets go on it (D61). No script can make that press, so the fire itself,
  a real blow of the whole session and its WSL step have not been tested.
- **Planned, not built:** ending launched trees through their jobs during a blow; a bounded wait
  and a fallback for the blow's WSL step; two smaller tray controls (end one tree, shut down WSL
  alone); stage 3 (the VRAM gate, admission for agents, the MCP server) and stage 4.
- **The first packaged release.** A zip on the repository's Releases page holds both programs and
  this guide; the programs are not code-signed (section \ref{releases}). Headroom can still be built
  from source.
:::

```{=latex}
\clearpage
\pagenumbering{arabic}
\setcounter{page}{1}
```
