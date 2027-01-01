import { NextRequest, NextResponse } from 'next/server';
export function middleware(req: NextRequest) {
  const t = req.cookies.get('session')?.value;
  if (!t) return NextResponse.redirect(new URL('/login', req.url));
  return NextResponse.next();
}