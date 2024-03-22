project('81voltd', 'c')

libmm = dependency('mm-glib')
libqrtr = meson.get_compiler('c').find_library('qrtr')

executable('81voltd',
  'main.c',
  'qvd-connection.c',
  'qvd-modem.c',
  'qvd-server.c',
  'qmi_imsd.c',
  dependencies : [libmm, libqrtr])
