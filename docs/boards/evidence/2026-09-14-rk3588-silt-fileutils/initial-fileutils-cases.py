"""Shared command-scoped Silt file utility and ANSI editor acceptance."""
def run_fileutils(session, persistence=False):
    cases = [
        ('uart-full-chunks', 'x=12345678; i=0; while [ $i -lt 7 ]; do x=$x$x; i=$((i+1)); done; printf "%s\\n" "$x"', b'\n' + b'12345678' * 128 + b'\n'),
        ('mkdir-parents', 'mkdir -p /var/lib/shell/utils/child; echo mkdir=$?', b'\nmkdir=0\n'),
        ('multiple-files', 'touch /var/lib/shell/utils/a /var/lib/shell/utils/b; echo touch=$?', b'\ntouch=0\n'),
        ('relative-write', 'cd /var/lib/shell/utils; echo FILEUTILS_DATA > a; cat a', b'\nFILEUTILS_DATA\n'),
        ('touch-preserves', 'touch a; cat a', b'\nFILEUTILS_DATA\n'),
        ('copy', 'cp a b; cat b', b'\nFILEUTILS_DATA\n'),
        ('copy-same-file', 'cp a a; echo same=$?; cat a', b'\nsame=1\nFILEUTILS_DATA\n'),
        ('enumeration', 'ls .', b'\na\n'),
        ('remove-directory-denied', 'rm -f child; echo dir=$?', b'\ndir=1\n'),
        ('nonempty-directory', 'rmdir /var/lib/shell/utils; echo nonempty=$?', b'\nnonempty=1\n'),
        ('sync', 'sync a b; echo sync=$?', b'\nsync=0\n'),
        ('remove-file', 'rm a; test -f a; echo removed=$?', b'\nremoved=1\n'),
        ('missing-remove-status', 'rm a; echo missing=$?; rm -f a; echo force=$?', b'\nforce=0\n'),
        ('touch-no-create', 'touch -c absent; test -f absent; echo absent=$?', b'\nabsent=1\n'),
        ('remove-directory', 'rmdir child; test -d child; echo rmdir=$?', b'\nrmdir=1\n'),
        ('readonly-boundary', 'touch /bin/no-write; echo readonly=$?', b'\nreadonly=1\n'),
    ]
    passed = []
    for name, command, expected in cases:
        result = session.command(command)
        assert expected in result, (name, expected, result)
        if name == 'enumeration': assert b'\nb\n' in result and b'\nchild\n' in result, result
        if name == 'missing-remove-status': assert b'\nmissing=1\n' in result, result
        passed.append(name)
        print('FILEUTILS: PASS ' + name, flush=True)
    session.write(b'vi /var/lib/shell/utils/editor\r')
    session.until(b'\x1b[?25l', 60)
    session.write(b'iVI_SD_SAVED\x1b:wq\r')
    session.until(b'silt$ ', 90)
    result = session.command('cat /var/lib/shell/utils/editor')
    assert b'\nVI_SD_SAVED\n' in result, result
    passed.append('vi-create-save')
    session.write(b'vi /var/lib/shell/utils/editor\r')
    session.until(b'\x1b[?25l', 60)
    session.write(b':wq\r')
    session.until(b'silt$ ', 90)
    result = session.command('cat /var/lib/shell/utils/editor | wc -l')
    assert b'\n1\n' in result, result
    passed.append('vi-reopen-no-extra-newline')
    result = session.command('echo TERMINAL_RESTORED')
    assert b'\nTERMINAL_RESTORED\n' in result, result
    passed.append('vi-terminal-restore')
    for name, command, expected in [
        ('stale-file-handle', 'touch victim; exec 9<>victim; rm victim; touch victim; echo NEW > victim; cat <&9; echo stale=$?; exec 9<&-', b'\nstale=1\n'),
        ('replacement-isolation', 'cat victim; rm victim', b'\nNEW\n'),
        ('file-quota', 'i=0; while [ $i -lt 8 ]; do touch f$i || break; i=$((i+1)); done; echo quota=$i', b'\nquota=6\n'),
        ('quota-release', 'rm f0 f1 f2 f3 f4 f5; touch reuse; rm reuse; echo reuse=$?', b'\nreuse=0\n'),
    ]:
        result = session.command(command)
        assert expected in result, (name, expected, result)
        passed.append(name)
        print('FILEUTILS: PASS ' + name, flush=True)
    if not persistence:
        result = session.command('rm b editor; cd /; rmdir /var/lib/shell/utils; echo cleanup=$?')
        assert b'\ncleanup=0\n' in result, result
        passed.append('cleanup')
    return passed
