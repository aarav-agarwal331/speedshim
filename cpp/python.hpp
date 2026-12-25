// Moving numbers between Python and C++, shared by the page engine and the text code.
#pragma once
#include <pybind11/pybind11.h>

#include "num.hpp"

namespace speedshim {
namespace py = pybind11;

inline py::object to_py(Num n) {
    PyObject* o = n.is_int ? PyLong_FromLongLong((long long)n.v) : PyFloat_FromDouble(n.v);
    if (!o) throw py::error_already_set();
    return py::reinterpret_steal<py::object>(o);
}

inline Num to_num(py::handle h) {
    if (PyFloat_CheckExact(h.ptr())) return Num::f(PyFloat_AS_DOUBLE(h.ptr()));
    if (PyLong_CheckExact(h.ptr())) {
        double d = PyLong_AsDouble(h.ptr());
        if (PyErr_Occurred()) throw py::error_already_set();
        return make(d, true);
    }
    throw Bail{"not a plain number"};
}

// A page can hold thousands of new dictionaries, none of them garbage. Python's cycle
// collector would scan them again and again while they are being made.
struct PauseGC {
    bool was_on = PyGC_Disable();
    ~PauseGC() {
        if (was_on) PyGC_Enable();
    }
};

}  // namespace speedshim
