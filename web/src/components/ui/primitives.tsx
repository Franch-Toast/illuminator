import { forwardRef, type ButtonHTMLAttributes, type HTMLAttributes, type InputHTMLAttributes, type ReactNode } from 'react'

// Source form of the shadcn/ui button, badge, card and input primitives.
// Native elements cover the slots used here without runtime component dependencies.
export const Button = forwardRef<HTMLButtonElement, ButtonHTMLAttributes<HTMLButtonElement> & {
  variant?: 'default' | 'outline' | 'ghost' | 'danger'
}>(({ className = '', variant = 'default', type = 'button', ...props }, ref) =>
  <button ref={ref} data-slot="button" type={type} className={`button button-${variant} ${className}`} {...props} />)
Button.displayName = 'Button'

export const Input = forwardRef<HTMLInputElement, InputHTMLAttributes<HTMLInputElement>>(
  ({ className = '', ...props }, ref) => <input ref={ref} data-slot="input" className={`field ${className}`} {...props} />,
)
Input.displayName = 'Input'

export function Card({ className = '', ...props }: HTMLAttributes<HTMLElement>) {
  return <section data-slot="card" className={`card ${className}`} {...props} />
}

export function Badge({ className = '', ...props }: HTMLAttributes<HTMLSpanElement>) {
  return <span data-slot="badge" className={`badge ${className}`} {...props} />
}

export function Status({ tone, children }: { tone: string; children: ReactNode }) {
  return <Badge className={`status-${tone}`}><span aria-hidden="true" className="status-dot" />{children}</Badge>
}
