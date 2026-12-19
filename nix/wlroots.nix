wlroots:
wlroots.overrideAttrs (old: {
  patches = (old.patches or [ ]) ++ [ ./cursor-white.patch ];
})
