# ~/.profile — read by a *login* shell, which is what login(1) execs.
#
# bash reads ~/.bashrc for interactive non-login shells and this file for
# login shells, and never both.  Since every shell on this system now arrives
# through getty -> login -> `-bash`, without this line the prompt, aliases and
# PATH in ~/.bashrc would simply never be applied.
if [ -r "$HOME/.bashrc" ]; then
    . "$HOME/.bashrc"
fi

# The desktop is started at boot by /etc/inittab (/sbin/desktop-session), so
# a console login must not start a second session.  To bring one up by hand,
# run /sbin/desktop-session (or /sbin/start-weston for a Weston session).
