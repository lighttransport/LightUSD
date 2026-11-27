"""Create a Linux surfaceless EGL OpenGL context for OpenUSD Storm."""
import ctypes
import os


class HeadlessEGL:
    def __init__(self):
        os.environ['EGL_PLATFORM'] = 'surfaceless'
        self.egl = ctypes.CDLL('libEGL.so.1')
        ptr, integer = ctypes.c_void_p, ctypes.c_int

        def api(name, result, arguments):
            function = getattr(self.egl, name)
            function.restype = result
            function.argtypes = arguments
            return function

        self.get_error = api('eglGetError', integer, [])
        get_display = api('eglGetDisplay', ptr, [ptr])
        initialize = api('eglInitialize', integer, [ptr, ctypes.POINTER(integer), ctypes.POINTER(integer)])
        bind_api = api('eglBindAPI', integer, [integer])
        choose_config = api('eglChooseConfig', integer,
                            [ptr, ctypes.POINTER(integer), ctypes.POINTER(ptr), integer, ctypes.POINTER(integer)])
        create_surface = api('eglCreatePbufferSurface', ptr, [ptr, ptr, ctypes.POINTER(integer)])
        create_context = api('eglCreateContext', ptr, [ptr, ptr, ptr, ctypes.POINTER(integer)])
        self.make_current = api('eglMakeCurrent', integer, [ptr, ptr, ptr, ptr])
        self.destroy_context = api('eglDestroyContext', integer, [ptr, ptr])
        self.destroy_surface = api('eglDestroySurface', integer, [ptr, ptr])
        self.terminate = api('eglTerminate', integer, [ptr])
        self.display = self.surface = self.context = None

        def require(result, operation):
            if not result:
                raise RuntimeError(f'{operation} failed (EGL error 0x{self.get_error():04x})')

        try:
            self.display = get_display(None)
            require(self.display, 'eglGetDisplay')
            major, minor = integer(), integer()
            require(initialize(self.display, ctypes.byref(major), ctypes.byref(minor)), 'eglInitialize')
            require(bind_api(0x30A2), 'eglBindAPI(OpenGL)')
            # Pbuffer surface, OpenGL renderable, 8-bit RGBA.
            attributes = (integer * 13)(0x3033, 1, 0x3040, 8, 0x3024, 8,
                                        0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038)
            config, count = ptr(), integer()
            require(choose_config(self.display, attributes, ctypes.byref(config), 1,
                                  ctypes.byref(count)) and count.value, 'eglChooseConfig')
            dimensions = (integer * 5)(0x3057, 1, 0x3056, 1, 0x3038)
            self.surface = create_surface(self.display, config, dimensions)
            require(self.surface, 'eglCreatePbufferSurface')
            context_attributes = (integer * 1)(0x3038)
            self.context = create_context(self.display, config, None, context_attributes)
            require(self.context, 'eglCreateContext')
            require(self.make_current(self.display, self.surface, self.surface, self.context),
                    'eglMakeCurrent')
        except Exception:
            self.close()
            raise

    def close(self):
        if not self.display:
            return
        self.make_current(self.display, None, None, None)
        if self.context:
            self.destroy_context(self.display, self.context)
        if self.surface:
            self.destroy_surface(self.display, self.surface)
        self.terminate(self.display)
        self.display = self.surface = self.context = None
