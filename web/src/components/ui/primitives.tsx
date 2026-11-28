// Adapted from shadcn/ui new-york-v4 (MIT); React 18 refs and local theme tokens.
import { forwardRef, type ButtonHTMLAttributes, type HTMLAttributes, type InputHTMLAttributes, type ReactNode, type ComponentPropsWithoutRef, type ElementRef } from 'react'
import { Slot, Checkbox as CheckboxPrimitive, Select as SelectPrimitive, Tooltip as TooltipPrimitive, Tabs as TabsPrimitive, Dialog as DialogPrimitive, Progress as ProgressPrimitive, Separator as SeparatorPrimitive } from 'radix-ui'
import { cva } from 'class-variance-authority'
import { Check, ChevronDown, X } from 'lucide-react'
import { cn } from '../../lib/utils'

const buttonVariants = cva('button inline-flex shrink-0 items-center justify-center gap-2 whitespace-nowrap rounded-md text-sm font-medium transition-colors disabled:pointer-events-none disabled:opacity-50 [&_svg]:size-4', {
  variants: { variant: { default: 'button-default', outline: 'button-outline', ghost: 'button-ghost', danger: 'button-danger' }, size: { default: 'min-h-9 px-3 py-2', icon: 'size-9 p-2', sm: 'min-h-8 px-2 py-1 text-xs' } },
  defaultVariants: { variant: 'default', size: 'default' },
})
export const Button = forwardRef<HTMLButtonElement, ButtonHTMLAttributes<HTMLButtonElement> & { asChild?: boolean; variant?: 'default' | 'outline' | 'ghost' | 'danger'; size?: 'default' | 'icon' | 'sm' }>(
  ({ className, variant, size, asChild, type = 'button', ...props }, ref) => {
    const Comp = asChild ? Slot.Root : 'button'
    return <Comp data-slot="button" ref={ref} type={type} className={cn(buttonVariants({ variant, size }), className)} {...props} />
  })
Button.displayName = 'Button'
export const Input = forwardRef<HTMLInputElement, InputHTMLAttributes<HTMLInputElement>>(({ className, ...props }, ref) => <input data-slot="input" ref={ref} className={cn('field', className)} {...props} />)
Input.displayName = 'Input'
export const Card = forwardRef<HTMLElement, HTMLAttributes<HTMLElement>>(({ className, ...props }, ref) => <section data-slot="card" ref={ref} className={cn('card', className)} {...props} />)
Card.displayName = 'Card'
export function Badge({ className, ...props }: HTMLAttributes<HTMLSpanElement>) { return <span data-slot="badge" className={cn('badge', className)} {...props} /> }
export function Status({ tone, children }: { tone: string; children: ReactNode }) { return <Badge className={`status-${tone}`}><span aria-hidden="true" className="status-dot" />{children}</Badge> }

export const Checkbox = forwardRef<ElementRef<typeof CheckboxPrimitive.Root>, ComponentPropsWithoutRef<typeof CheckboxPrimitive.Root>>(({ className, ...props }, ref) =>
  <CheckboxPrimitive.Root ref={ref} data-slot="checkbox" className={cn('checkbox', className)} {...props}><CheckboxPrimitive.Indicator><Check aria-hidden="true" size={14} /></CheckboxPrimitive.Indicator></CheckboxPrimitive.Root>)
Checkbox.displayName = 'Checkbox'
export const Select = SelectPrimitive.Root
export const SelectValue = SelectPrimitive.Value
export const SelectTrigger = forwardRef<ElementRef<typeof SelectPrimitive.Trigger>, ComponentPropsWithoutRef<typeof SelectPrimitive.Trigger>>(({ className, children, ...props }, ref) =>
  <SelectPrimitive.Trigger ref={ref} className={cn('field select-trigger', className)} {...props}>{children}<SelectPrimitive.Icon><ChevronDown size={14} /></SelectPrimitive.Icon></SelectPrimitive.Trigger>)
SelectTrigger.displayName = 'SelectTrigger'
export const SelectContent = forwardRef<ElementRef<typeof SelectPrimitive.Content>, ComponentPropsWithoutRef<typeof SelectPrimitive.Content>>(({ className, children, ...props }, ref) =>
  <SelectPrimitive.Portal><SelectPrimitive.Content ref={ref} position="popper" sideOffset={4} className={cn('select-content', className)} {...props}><SelectPrimitive.ScrollUpButton>↑</SelectPrimitive.ScrollUpButton><SelectPrimitive.Viewport>{children}</SelectPrimitive.Viewport><SelectPrimitive.ScrollDownButton>↓</SelectPrimitive.ScrollDownButton></SelectPrimitive.Content></SelectPrimitive.Portal>)
SelectContent.displayName = 'SelectContent'
export const SelectItem = forwardRef<ElementRef<typeof SelectPrimitive.Item>, ComponentPropsWithoutRef<typeof SelectPrimitive.Item>>(({ className, children, ...props }, ref) =>
  <SelectPrimitive.Item ref={ref} className={cn('select-item', className)} {...props}><SelectPrimitive.ItemText>{children}</SelectPrimitive.ItemText><SelectPrimitive.ItemIndicator><Check size={14} /></SelectPrimitive.ItemIndicator></SelectPrimitive.Item>)
SelectItem.displayName = 'SelectItem'
export const TooltipProvider = TooltipPrimitive.Provider
export const Tooltip = TooltipPrimitive.Root
export const TooltipTrigger = TooltipPrimitive.Trigger
export const TooltipContent = forwardRef<ElementRef<typeof TooltipPrimitive.Content>, ComponentPropsWithoutRef<typeof TooltipPrimitive.Content>>(({ className, ...props }, ref) =>
  <TooltipPrimitive.Portal><TooltipPrimitive.Content ref={ref} sideOffset={6} className={cn('tooltip-content', className)} {...props} /></TooltipPrimitive.Portal>)
TooltipContent.displayName = 'TooltipContent'
export const Tabs = TabsPrimitive.Root
export const TabsList = forwardRef<ElementRef<typeof TabsPrimitive.List>, ComponentPropsWithoutRef<typeof TabsPrimitive.List>>(({ className, ...props }, ref) => <TabsPrimitive.List ref={ref} className={cn('tabs-list', className)} {...props} />)
TabsList.displayName = 'TabsList'
export const TabsTrigger = forwardRef<ElementRef<typeof TabsPrimitive.Trigger>, ComponentPropsWithoutRef<typeof TabsPrimitive.Trigger>>(({ className, ...props }, ref) => <TabsPrimitive.Trigger ref={ref} className={cn('tabs-trigger', className)} {...props} />)
TabsTrigger.displayName = 'TabsTrigger'
export const TabsContent = TabsPrimitive.Content
export const Dialog = DialogPrimitive.Root
export const DialogTrigger = DialogPrimitive.Trigger
export const DialogClose = DialogPrimitive.Close
export const DialogTitle = DialogPrimitive.Title
export const DialogDescription = DialogPrimitive.Description
export const DialogContent = forwardRef<ElementRef<typeof DialogPrimitive.Content>, ComponentPropsWithoutRef<typeof DialogPrimitive.Content> & { sheet?: boolean }>(({ className, children, sheet, ...props }, ref) =>
  <DialogPrimitive.Portal><DialogPrimitive.Overlay className="dialog-overlay" /><DialogPrimitive.Content ref={ref} className={cn(sheet ? 'sheet-content' : 'dialog-content', className)} {...props}>{children}<DialogPrimitive.Close asChild><Button variant="ghost" size="icon" className="dialog-close" aria-label="关闭设置"><X /></Button></DialogPrimitive.Close></DialogPrimitive.Content></DialogPrimitive.Portal>)
DialogContent.displayName = 'DialogContent'
export const Sheet = Dialog
export const SheetTrigger = DialogTrigger
export const SheetClose = DialogClose
export const SheetTitle = DialogTitle
export const SheetDescription = DialogDescription
export const SheetContent = forwardRef<ElementRef<typeof DialogPrimitive.Content>, ComponentPropsWithoutRef<typeof DialogPrimitive.Content>>((props, ref) => <DialogContent ref={ref} sheet {...props} />)
SheetContent.displayName = 'SheetContent'
export function Table({ className, ...props }: HTMLAttributes<HTMLTableElement>) { return <div className="table-scroll"><table data-slot="table" className={cn('table', className)} {...props} /></div> }
export function Alert({ className, ...props }: HTMLAttributes<HTMLDivElement>) { return <div data-slot="alert" role="alert" className={cn('alert', className)} {...props} /> }
export function Skeleton({ className, ...props }: HTMLAttributes<HTMLDivElement>) { return <div data-slot="skeleton" className={cn('skeleton animate-pulse rounded-md', className)} {...props} /> }
export const Progress = forwardRef<ElementRef<typeof ProgressPrimitive.Root>, ComponentPropsWithoutRef<typeof ProgressPrimitive.Root>>(({ className, value, ...props }, ref) => <ProgressPrimitive.Root ref={ref} value={value} className={cn('progress', className)} {...props}><ProgressPrimitive.Indicator style={{ transform: `translateX(-${100 - Math.max(0, Math.min(100, value ?? 0))}%)` }} /></ProgressPrimitive.Root>)
Progress.displayName = 'Progress'
export const Separator = forwardRef<ElementRef<typeof SeparatorPrimitive.Root>, ComponentPropsWithoutRef<typeof SeparatorPrimitive.Root>>(({ className, orientation = 'horizontal', decorative = true, ...props }, ref) => <SeparatorPrimitive.Root ref={ref} orientation={orientation} decorative={decorative} className={cn('separator', className)} {...props} />)
Separator.displayName = 'Separator'
