/*
 *    Copyright (C) 2016-2026 Grok Image Compression Inc.
 *
 *    This source code is free software: you can redistribute it and/or  modify
 *    it under the terms of the GNU Affero General Public License, version 3,
 *    as published by the Free Software Foundation.
 *
 *    This source code is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU Affero General Public License for more details.
 *
 *    You should have received a copy of the GNU Affero General Public License
 *    along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>

static atomic_int threadsCreated;

int threadCreationCount(void)
{
  return atomic_load(&threadsCreated);
}

// libstdc++ and rust std::thread both call pthread_create, so this definition counts every thread
int pthread_create(pthread_t* thread, const pthread_attr_t* attributes,
                   void* (*start)(void*), void* argument)
{
  typedef int (*PthreadCreate)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
  static PthreadCreate realPthreadCreate;
  if(!realPthreadCreate)
    realPthreadCreate = (PthreadCreate)dlsym(RTLD_NEXT, "pthread_create");
  atomic_fetch_add(&threadsCreated, 1);
  return realPthreadCreate(thread, attributes, start, argument);
}
