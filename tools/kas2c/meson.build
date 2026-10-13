src_tools_kas2c = files('kas2c.c')

prog_flex = find_program('flex', required: true)
prog_bison = find_program('bison', required: true)

gen_parser = generator(prog_bison,
                      output: ['@BASENAME@.c', '@BASENAME@.h'],
					  arguments: ['-d', '-o', '@OUTPUT0@', '@INPUT@'])

gen_lexer = generator(prog_flex,
                      output: '@BASENAME@.c',
					  arguments: ['-i', '-o', '@OUTPUT@', '@INPUT@'])

gen_output_parser = gen_parser.process('parser.y')
gen_output_lexer = gen_lexer.process('lexer.l')

# kas2c runs on the build machine; in a cross build to Windows it must not see
# the host's Windows defines (it would reach for _stricmp and friends).
kas2c_c_args = []
foreach a : c_base_args
	if a not in ['-D_WIN32', '-DWIN32', '-DWINDOWS']
		kas2c_c_args += a
	endif
endforeach

exe_tools_kas2c = executable('kas2c',
                             src_tools_kas2c,
		                     gen_output_parser,
		                     gen_output_lexer,
							 native: true,
		                     implicit_include_directories: true,
		                     dependencies: dep_sdl_native,
		                     c_args: kas2c_c_args)
